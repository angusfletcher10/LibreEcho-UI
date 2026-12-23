#include "beam.h"
#include "fft.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

constexpr int N = 2 * HOP, HISTORY = 160, FEATURES = 18, WORD = 124;
/* A hop is 16 ms. Every published ID gets the full pause window.
 * Unconfirmed peaks can expire sooner without a visible removal. */
constexpr int CONFIRM_HOPS = 3, HALF_SECOND = (RATE/2 + HOP-1)/HOP,
              PAUSE_GAP = (3*RATE + HOP-1)/HOP, LOCK_GAP = 140;
static const float tau = 6.28318530718f;
struct Feature { float v[FEATURES]; };

struct Track {
    int id, missed, age;
    float angle, strength;
    unsigned hold;
    float output_power, noise_power;
};

struct Beam::State {
    bool report = true;
    Mic mic[MICS];
    int count, tick, sequence, locked;
    Track track[TRACKS];
    uint8_t pending[SECTORS];
    float votes[SECTORS], history[HISTORY][SECTORS], floor;
    float win[N], input[MICS][HOP], overlap[TRACKS*3][HOP];
    float mask[TRACKS][HOP];
    C roots[HOP], spectrum[MICS][N], steering[SECTORS][HOP+1][MICS];
    Feature keyword[WORD];
    int length, cooldown, match_id[TRACKS];
    float threshold, cost[TRACKS][WORD+1];
};

using State = Beam::State;

static float power(C x)
{
    return x.real()*x.real() + x.imag()*x.imag();
}

static int wrap(int a) { return (a + SECTORS) % SECTORS; }
static float delta(float a, float b) { return remainderf(a-b, SECTORS); }

static void fft(const State *b, C a[N], int inverse)
{
    transform(b->roots, a, inverse);
}

int Beam::hold(int id, unsigned hops)
{
    State *b = state.get();
    for (int i = 0; i < TRACKS; i++) {
        Track *t = &b->track[i];
        if (t->id == id && t->age >= CONFIRM_HOPS) {
            t->hold = hops;
            return 0;
        }
    }
    return -1;
}

bool Beam::held(int id) const
{
    const State *b = state.get();
    for (int i = 0; i < TRACKS; i++)
        if (b->track[i].id == id && b->track[i].hold) return true;
    return false;
}

static std::unique_ptr<State> create(const Mic *mics, int count)
{
    auto b = std::make_unique<State>();
    b->count = count;
    memcpy(b->mic, mics, count * sizeof(Mic));
    for (int i = 0; i < N; i++) b->win[i] = sinf(tau*(i+.5f)/(2*N));
    for (int i = 0; i < HOP; i++) b->roots[i] = phasor(-I*tau*(float)i/(float)N);
    for (int a = 0; a < SECTORS; a++) {
        float theta = tau*a/SECTORS;
        for (int m = 0; m < count; m++) {
            float seconds = (sinf(theta)*mics[m].x + cosf(theta)*mics[m].y)/343000;
            for (int k = 0; k <= HOP; k++)
                b->steering[a][k][m] = phasor(I*tau*(float)k*(float)RATE/(float)N*seconds);
        }
    }
    return b;
}

/* Each coherent speech-band bin votes for its best plane wave. Combining
 * these votes instead of taking a single broad-band maximum lets concurrent
 * speakers occupying different bins form separate peaks. */
static void localize(State *b, Frame *frame)
{
    float hist[SECTORS] = {}, peak = 0;
    float *row = b->history[b->tick % HISTORY];
    memset(row, 0, SECTORS * sizeof(float));
    for (int k = 16; k <= 128; k++) {
        C phase[MICS];
        float energy = 0;
        for (int m = 0; m < b->count; m++) {
            C x = b->spectrum[m][k];
            float amp = sqrtf(power(x));
            energy += amp;
            phase[m] = std::conj(x) / (amp + 1e-8f);
        }
        energy /= b->count;
        if (energy < 0.002f) continue;
        float best = 0;
        int dir = 0;
        for (int a = 0; a < SECTORS; a++) {
            C z = 0;
            for (int m = 0; m < b->count; m++)
                z += phase[m] * b->steering[a][k][m];
            float score = power(z);
            if (score > best) {
                best = score;
                dir = a;
            }
        }
        float fit = best/(b->count*b->count);
        if (fit > .65f) hist[dir] += (fit-.65f)*sqrtf(energy);
    }
    for (int a = 0; a < SECTORS; a++) {
        for (int j = -3; j <= 3; j++)
            row[a] += (4-abs(j)) * hist[wrap(a+j)] / 16;
        b->votes[a] = .76f*b->votes[a] + .24f*row[a];
        peak = fmaxf(peak, b->votes[a]);
    }
    for (int a = 0; a < SECTORS; a++)
        frame->votes[a] = (uint8_t)lrintf(255*b->votes[a]/fmaxf(.15f, peak));
    b->floor = fmaxf(.055f, .095f*peak);
}

static int available_slot(const State *b, const int used[TRACKS])
{
    int oldest = -1;
    for (int s = 0; s < TRACKS; ++s) {
        const Track *t = &b->track[s];
        if (!t->id) return s;
        if (used[s] || t->hold || t->id == b->locked || t->missed < HALF_SECOND) continue;
        if (oldest < 0 || t->missed > b->track[oldest].missed) oldest = s;
    }
    return oldest;
}

/* Match returning sources before assigning new peaks. A louder newcomer
 * must not reclaim the slot of a quieter speaker resuming in this hop. */
static void associate(State *b)
{
    float candidates[SECTORS];
    int used[TRACKS] = {};
    int incoming[TRACKS], count = 0;
    memcpy(candidates, b->votes, sizeof(candidates));
    for (int j = 0; j < TRACKS; j++) {
        int a = 0;
        for (int k = 1; k < SECTORS; k++)
            if (candidates[k] > candidates[a]) a = k;
        if (candidates[a] < b->floor) break;
        for (int k = -7; k <= 7; k++) candidates[wrap(a+k)] = 0;
        int slot = -1;
        float distance = 6.5f;
        for (int s = 0; s < TRACKS; s++) {
            Track *t = &b->track[s];
            if (!t->id) continue;
            float d = fabsf(delta(a, t->angle));
            if (!used[s] && d < distance) { distance = d; slot = s; }
        }
        if (slot < 0) {
            incoming[count++] = a;
            continue;
        }
        Track *t = &b->track[slot];
        used[slot] = 1;
        t->angle += .35f * delta(a, t->angle);
        if (t->angle < 0) t->angle += SECTORS;
        if (t->angle >= SECTORS) t->angle -= SECTORS;
        t->strength = b->votes[a];
        t->missed = 0;
        ++t->age;
    }
    uint8_t pending[SECTORS] = {};
    for (int i = 0; i < count; ++i) {
        int slot = available_slot(b,used);
        if (slot < 0) break;
        int a = incoming[i];
        if (b->track[slot].id) {
            /* Require three successive peaks within 10 degrees before
             * eviction. Keep the old ID during that decision. A replacement
             * then gets the usual warmup to flush the old beam's overlap. */
            int prior = 0;
            for (int j = -2; j <= 2; ++j) {
                int hits = b->pending[wrap(a+j)];
                if (hits > prior) prior = hits;
            }
            if (prior < CONFIRM_HOPS-1) { pending[a] = prior+1; continue; }
        }
        Track fresh = {};
        fresh.id = ++b->sequence;
        fresh.angle = (float)a;
        fresh.strength = b->votes[a];
        fresh.age = 1;
        b->track[slot] = fresh;
        used[slot] = 1;
    }
    memcpy(b->pending,pending,sizeof(pending));
    for (int s = 0; s < TRACKS; s++) {
        Track *t = &b->track[s];
        if (!t->id || used[s]) continue;
        t->strength *= .8f;
        if (t->missed <= PAUSE_GAP) ++t->missed;
        if (t->id == b->locked && t->missed > LOCK_GAP) b->locked = 0;
        int expiry = t->age >= CONFIRM_HOPS ? PAUSE_GAP : HALF_SECOND;
        if (!t->hold && t->id != b->locked && t->missed > expiry) *t = Track{};
    }
}

static void lock_wake(State *b, const Wake *wake)
{
    /* Reward evidence during the word over established background activity.
     * A mono detector supplies timing, not speaker identity. Abstain on ties. */
    int end = wake->frame/HOP;
    float first = 0, second = 0;
    int id = 0;
    for (int s = 0; s < TRACKS; s++) {
        Track *t = &b->track[s];
        if (!t->id || t->age < CONFIRM_HOPS || t->missed > 8) continue;
        float score = 0;
        if (wake->bearing >= 0) {
            score = 1 - fabsf(delta(t->angle, wake->bearing/5.f))/6;
        } else {
            float recent = 0, before = 0;
            for (int j = 0; j < 88 && end >= j; j++) {
                int tick = end - j;
                if (tick > b->tick || b->tick - tick >= HISTORY) continue;
                float *row = b->history[tick % HISTORY];
                int a = wrap((int)lrintf(t->angle));
                float hit = 0;
                for (int q = -2; q <= 2; q++) hit = fmaxf(hit, row[wrap(a+q)]);
                if (j < 38) recent += hit;
                else before += hit;
            }
            score = recent/(1 + before*.45f);
        }
        if (score > first) { second = first; first = score; id = t->id; }
        else second = fmaxf(second, score);
    }
    b->locked = first > 1.12f * second && first > .12f ? id : 0;
}

static C dot(const C *a, const C *b, int n)
{
    C z = 0;
    for (int i = 0; i < n; i++) z += std::conj(a[i]) * b[i];
    return z;
}

/* Loaded minimum-variance weights. For one or two interferers U, solve
 * (I + 16 U U^H / M)^-1 a via a 1x1 or 2x2 Gram matrix, then normalise
 * the response towards a. Shrink towards delay-and-sum at poor conditioning. */
static void weights(const C *a, const C *u, const C *v, int n, C *w)
{
    if (!u) {
        for (int i = 0; i < n; i++) w[i] = a[i]/(float)n;
        return;
    }
    float d = n * 1.0625f;
    C x = dot(u,a,n)/d, y = 0;
    if (v) {
        C cross = dot(u,v,n), h = dot(u,a,n), g = dot(v,a,n);
        float det = d*d - power(cross);
        x = (d*h - cross*g)/det;
        y = (d*g - std::conj(cross)*h)/det;
    }
    for (int i = 0; i < n; i++) w[i] = a[i] - u[i]*x - (v ? v[i]*y : C());
    float norm = fmaxf(.0001f, dot(a,w,n).real());
    for (int i = 0; i < n; i++) w[i] /= norm;
    float noise = dot(w,w,n).real();
    if (noise > 1) {
        float blend = sqrtf((1-1.f/n)/(noise-1.f/n));
        for (int i = 0; i < n; i++)
            w[i] = blend*w[i] + (1-blend)*a[i]/(float)n;
    }
}

/* Small, speaker-dependent keyword spotter. Compare normalised sub-band
 * envelopes on each steered stream, with subsequence dynamic time warping.
 * This is a local template experiment, not a learned speaker identifier. */
static float features(const C *x, Feature *f)
{
    static const int edge[FEATURES+1] = {
        6,9,12,15,18,21,25,29,34,40,47,55,64,75,88,103,120,141,166
    };
    float total = 0;
    for (int i = 0; i < FEATURES; i++) {
        float e = 0;
        for (int k = edge[i]; k < edge[i+1]; k++) e += power(x[k]);
        f->v[i] = sqrtf(e);
        total += e;
    }
    float norm = total > .0001f ? 1/sqrtf(total) : 0;
    for (int i = 0; i < FEATURES; i++) f->v[i] *= norm;
    return total;
}

int Beam::enroll(const int16_t *word, int n, float threshold)
{
    State *b = state.get();
    float e[WORD], peak = 0;
    int last = 0;
    for (int i = 0; i+N <= n && last < WORD; i += HOP) {
        C spectrum[N];
        for (int t = 0; t < N; t++) spectrum[t] = word[i+t]*b->win[t]/32768;
        fft(b,spectrum,0);
        e[last] = features(spectrum, &b->keyword[last]);
        peak = fmaxf(peak, e[last++]);
    }
    int first = 0;
    while (first < last && e[first] < peak*.001f) first++;
    while (last > first && e[last-1] < peak*.001f) last--;
    if (last-first < 12 || peak < .001f) return -1;
    b->length = last-first;
    memmove(b->keyword, b->keyword+first, b->length*sizeof(Feature));
    b->threshold = threshold;
    return 0;
}

static float match(State *b, int slot, int id, const C *x)
{
    float *row = b->cost[slot];
    if (b->match_id[slot] != id) {
        for (int i = 1; i <= b->length; i++) row[i] = 1000;
        b->match_id[slot] = id;
    }
    Feature f;
    features(x,&f);
    float diagonal = 0;
    for (int i = 1; i <= b->length; i++) {
        float sim = 0;
        for (int j = 0; j < FEATURES; j++) sim += f.v[j]*b->keyword[i-1].v[j];
        float next = 1-sim + fminf(diagonal, .2f + fminf(row[i],row[i-1]));
        diagonal = row[i];
        row[i] = next;
    }
    return fmaxf(0,1-row[b->length]/b->length);
}

static int16_t pcm(float value)
{
    return (int16_t)lrintf(fmaxf(-32768, fminf(32767, value*32768)));
}

static void synth(State *b, int slot, C *spectrum, int16_t *out)
{
    for (int k = 1; k < HOP; k++) spectrum[N-k] = std::conj(spectrum[k]);
    fft(b, spectrum, 1);
    for (int i = 0; i < HOP; i++) {
        out[i] = pcm(b->overlap[slot][i] + spectrum[i].real()*b->win[i]);
        b->overlap[slot][i] = spectrum[i+HOP].real()*b->win[i+HOP];
    }
}

/* Residual after projecting one frequency bin onto the expected wavefront.
 * Even where a small array cannot form a deep null, the ratio between
 * residuals gives a soft, signal-dependent measure of which source dominates. */
static float residual(const State *b, int k, const C *a)
{
    C mean = 0;
    for (int m = 0; m < b->count; m++) mean += std::conj(a[m])*b->spectrum[m][k];
    mean /= (float)b->count;
    float error = 1e-9f;
    for (int m = 0; m < b->count; m++)
        error += power(b->spectrum[m][k] - a[m]*mean);
    return error;
}

static void render(State *b, Frame *f, Audio *out)
{
    static const int bins[BANDS] = {16,32,64,96,128};
    int16_t linear[TRACKS][HOP], baseline[TRACKS][HOP];
    for (int s = 0; s < TRACKS; s++) {
        C beam[N] = {}, base[N] = {}, filtered[N] = {};
        float mask[HOP] = {}, noise[HOP] = {};
        int dir = f->bearing[s], other[2], count = 0;
        if (dir >= 0) {
            for (int j = 0; j < TRACKS; j++) {
                if (j != s && f->bearing[j] >= 0 && b->track[j].missed < 16 &&
                    fabsf(delta(dir, f->bearing[j])) >= 6)
                    other[count++] = f->bearing[j];
            }
            for (int k = 1; k < HOP; k++) {
                C w[MICS];
                C *a = b->steering[dir][k];
                C *u = count && k >= 8 ? b->steering[other[0]][k] : nullptr;
                C *v = count == 2 && k >= 8 ? b->steering[other[1]][k] : nullptr;
                weights(a,u,v,b->count,w);
                for (int m = 0; m < b->count; m++) {
                    beam[k] += std::conj(w[m])*b->spectrum[m][k];
                    if (b->report)
                        base[k] += std::conj(a[m])*b->spectrum[m][k]/(float)b->count;
                }
                mask[k] = 1;
                int speech = k >= 16 && k <= 128;
                float own = count || speech ? residual(b,k,a) : 0;
                float rival = INFINITY;
                if (count) {
                    rival = residual(b,k,b->steering[other[0]][k]);
                    if (count == 2)
                        rival = fminf(rival,residual(b,k,b->steering[other[1]][k]));
                    mask[k] = .055f + .945f*rival/(own+rival);
                }
                /* Removing a coherent wave leaves M-1 noise dimensions.
                 * Project independent mic noise through the actual weights.
                 * A better fit to a rival counts as leakage in this bin. */
                if (speech)
                    noise[k] = rival < own ? power(beam[k]) :
                        own * dot(w,w,b->count).real() / (b->count-1);
                if (!b->report) continue;
                for (int band = 0; band < BANDS; band++) {
                    if (k != bins[band]) continue;
                    for (int i = 0; i < SECTORS; i++) {
                        float p = power(dot(w,b->steering[i][k],b->count));
                        float db = 10*log10f(fmaxf(1e-4f,p));
                        f->gain[s][band][i] = lrintf(64+2*fmaxf(-32,db));
                    }
                }
            }
        }
        if (b->length && dir >= 0 && b->track[s].missed <= 8)
            f->similarity[s] = match(b,s,f->id[s],beam);
        float output = 0, background = 0;
        for (int k = 1; k < HOP; k++) {
            float g = .75f*mask[k] + .125f*(mask[k-1]+mask[k < HOP-1 ? k+1 : k]);
            float previous = b->mask[s][k];
            float smoothed = g + .15f*(previous-g);
            b->mask[s][k] = smoothed;
            filtered[k] = beam[k]*smoothed;
            if (k >= 16 && k <= 128) {
                output += power(filtered[k]);
                background += noise[k]*smoothed*smoothed;
            }
        }
        if (dir >= 0) {
            /* Smooth powers for ~300 ms before subtracting noise. Track
             * replacement resets both averages, including on slot reuse. */
            Track *t = &b->track[s];
            t->output_power += .052f*(output-t->output_power);
            t->noise_power += .052f*(background-t->noise_power);
            float signal = fmaxf(0, t->output_power-t->noise_power);
            float ratio = signal/(t->noise_power+1e-6f);
            f->snr_db[s] = 10*log10f(fminf(1e4f, fmaxf(1e-4f,ratio)));
        }
        synth(b,s,filtered,out->source[s]);
        if (b->report) {
            synth(b,s+TRACKS,beam,linear[s]);
            synth(b,s+2*TRACKS,base,baseline[s]);
        }
    }
    if (b->cooldown > 0) b->cooldown--;
    if (b->length && !b->cooldown && !f->wake) {
        int best = -1;
        float first = 0, second = 0;
        for (int s = 0; s < TRACKS; s++) {
            float score = f->similarity[s];
            if (score > first) { second = first; first = score; best = s; }
            else second = fmaxf(second,score);
        }
        if (first >= b->threshold && first-second >= .035f) {
            b->locked = f->id[best];
            b->cooldown = 75;
            f->wake = 2;
            f->target = best;
        }
    }
    if (f->target >= 0) {
        memcpy(out->focus,out->source[f->target],sizeof(out->focus));
        if (b->report) {
            memcpy(out->linear,linear[f->target],sizeof(out->linear));
            memcpy(out->baseline,baseline[f->target],sizeof(out->baseline));
        }
    }
}

static void process(State *b, const uint8_t *samples, int n, const Wake *wake,
                    Frame *f, Audio *out)
{
    memset(f,0,sizeof(*f));
    memset(out,0,sizeof(*out));
    float average[HOP] = {};
    for (int m = 0; m < b->count; m++) {
        const Mic *mic = &b->mic[m];
        for (int i = 0; i < HOP; i++) {
            float x = i < n ? decode(samples+i*STRIDE, mic->lane)*mic->gain/32768 : 0;
            b->spectrum[m][i] = b->input[m][i]*b->win[i];
            b->spectrum[m][i+HOP] = x*b->win[i+HOP];
            b->input[m][i] = x;
            average[i] += x/b->count;
        }
        fft(b,b->spectrum[m],0);
    }
    for (int i = 0; i < HOP; i++) out->sum[i] = pcm(average[i]);
    localize(b,f);
    associate(b);
    if (wake) {
        lock_wake(b,wake);
        f->wake = 1;
    }
    f->target = -1;
    for (int s = 0; s < TRACKS; s++) {
        Track *t = &b->track[s];
        f->id[s] = t->id;
        f->bearing[s] = t->age >= CONFIRM_HOPS ? wrap((int)lrintf(t->angle)) : -1;
        f->strength[s] = t->strength;
        f->held[s] = t->hold != 0;
        if (t->hold) --t->hold;
        if (t->id && t->id == b->locked) f->target = s;
    }
    render(b,f,out);
    ++b->tick;
}

Beam::Beam(const Mic *mics, int count, Output output) : state(create(mics,count))
{
    state->report = output == Output::Report;
}
Beam::~Beam() = default;

void Beam::process(const uint8_t *samples, int n, const Wake *wake, Frame *frame, Audio *out)
{
    ::process(state.get(),samples,n,wake,frame,out);
}
