/* A track-independent discovery beam. The background estimate lags by
 * 960 ms so a new talker does not immediately get classified as noise. */
#include "spatial.h"
#include "fft.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

constexpr int N = HOP*2, LOW = 4, HIGH = 192, LOOKS = 36, DELAY = 60;
static const float tau = 6.28318530718f;

struct Band {
    C plane[LOOKS][MICS], noise[MICS][MICS], inverse[MICS][MICS];
    C old[DELAY][MICS];
    float norm[LOOKS];
};

struct Channel {
    float previous[MICS][HOP], overlap[HOP];
    C x[MICS][N];
};

struct Spatial::State {
    Band band[HIGH+1];
    C roots[HOP];
    float win[N], fast[LOOKS], slow[LOOKS];
    float recent[LOOKS], background[LOOKS], past[DELAY][LOOKS];
    Channel mix, ref;
    Mic mics[MICS];
    int count;
    uint64_t tick;
    int locked, fixed, candidate, matches, rendered;
};

using State = Spatial::State;

static std::unique_ptr<State> create(const Mic *mics, int count)
{
    auto s = std::make_unique<State>();
    s->locked = -1;
    s->count = count;
    for (int m = 0; m < count; m++)
        s->mics[m] = mics[m];
    for (int i = 0; i < HOP; i++) s->roots[i] = phasor(-I*tau*(float)i/(float)N);
    for (int i = 0; i < N; i++) s->win[i] = sinf(tau*(i+.5f)/(2*N));
    for (int a = 0; a < LOOKS; a++) {
        for (int m = 0; m < count; m++) {
            float theta = tau*a/LOOKS;
            float delay = (sinf(theta)*mics[m].x+cosf(theta)*mics[m].y)/343000;
            for (int k = LOW; k <= HIGH; k++)
                s->band[k].plane[a][m] = phasor(I*tau*(float)k*(float)RATE/(float)N*delay);
        }
    }
    return s;
}

/* Keep the last pre-wake noise model for the command. The listening
 * direction may follow speech locally but cannot jump across the room. */
static void lock(State *s, int angle)
{
    if (!s->tick)
        for (int k = LOW; k <= HIGH; ++k)
            for (int m = 0; m < MICS; m++) {
                s->band[k].inverse[m][m] = 1;
                for (int a = 0; a < LOOKS; a++) s->band[k].norm[a] = 1.f/s->count;
            }
    s->locked = ((angle+5)/10)%LOOKS;
    s->matches = 0;
    memset(s->fast, 0, sizeof(s->fast));
}

static void apply(const Band *b, const C *x, C *y);
static C inner(const C *x, const C *y);

static void fixed(State *s, int angle)
{
    lock(s, angle);
    s->fixed = 1;
    /* A fixed subscription can point between the search grid directions. */
    float theta = tau*angle/360;
    for (int k = LOW; k <= HIGH; ++k) {
        Band *b = &s->band[k];
        for (int m = 0; m < s->count; m++) {
            float delay = (sinf(theta)*s->mics[m].x+cosf(theta)*s->mics[m].y)/343000;
            b->plane[s->locked][m] = phasor(I*tau*(float)k*(float)RATE/(float)N*delay);
        }
        C v[MICS];
        apply(b, b->plane[s->locked], v);
        b->norm[s->locked] = 1/fmaxf(1e-9f, inner(b->plane[s->locked], v).real());
    }
}

static void apply(const Band *b, const C *x, C *y)
{
    for (int i = 0; i < MICS; i++) {
        y[i] = 0;
        for (int j = 0; j < MICS; j++) y[i] += b->inverse[i][j]*x[j];
    }
}

static C inner(const C *x, const C *y)
{
    C v = 0;
    for (int i = 0; i < MICS; i++) v += std::conj(x[i])*y[i];
    return v;
}

/* Diagonal loading keeps the Hermitian matrix positive definite, including
 * in silence. Solve all seven columns together once per 128 ms. */
static void design(Band *b)
{
    C matrix[MICS][MICS];
    memcpy(matrix, b->noise, sizeof(matrix));
    for (auto &row : b->inverse)
        for (C &value : row) value = 0;
    float load = 1e-5f;
    for (int i = 0; i < MICS; i++) load += .04f*matrix[i][i].real()/MICS;
    for (int i = 0; i < MICS; i++) {
        matrix[i][i] += load;
        b->inverse[i][i] = 1;
    }
    for (int i = 0; i < MICS; i++) {
        float scale = 1/matrix[i][i].real();
        for (int j = 0; j < MICS; j++) {
            matrix[i][j] *= scale;
            b->inverse[i][j] *= scale;
        }
        for (int r = 0; r < MICS; r++) {
            if (r == i) continue;
            C v = matrix[r][i];
            for (int j = 0; j < MICS; j++) {
                matrix[r][j] -= v*matrix[i][j];
                b->inverse[r][j] -= v*b->inverse[i][j];
            }
        }
    }
    for (int a = 0; a < LOOKS; a++) {
        C v[MICS];
        apply(b, b->plane[a], v);
        b->norm[a] = 1/fmaxf(1e-9f, inner(b->plane[a], v).real());
    }
}

static void analysis(State *s, Channel *c, const uint8_t *raw, const int16_t *ref)
{
    for (int m = 0; m < MICS; m++) {
        for (int i = 0; i < HOP; i++) {
            float sample = ref ? ref[i*MICS+m] :
                decode(raw+i*STRIDE, s->mics[m].lane)*s->mics[m].gain;
            c->x[m][i] = c->previous[m][i]*s->win[i];
            c->previous[m][i] = sample/32768.f;
            c->x[m][HOP+i] = c->previous[m][i]*s->win[HOP+i];
        }
        transform(s->roots, c->x[m], 0);
    }
}

static void synthesis(State *s, const Channel &input, float *overlap, int a, int16_t *output)
{
    C y[N] = {};
    for (int k = LOW; k <= HIGH; k++) {
        Band *b = &s->band[k];
        C x[MICS], v[MICS];
        for (int m = 0; m < MICS; m++) x[m] = input.x[m][k];
        apply(b, x, v);
        y[k] = inner(b->plane[a], v)*b->norm[a];
        y[N-k] = std::conj(y[k]);
    }
    transform(s->roots, y, 1);
    for (int i = 0; i < HOP; i++) {
        float value = overlap[i]+y[i].real()*s->win[i];
        output[i] = lrintf(fminf(32767, fmaxf(-32768, value*32768)));
        overlap[i] = y[i+HOP].real()*s->win[i+HOP];
    }
}

/* The votes measure coherent energy after whitening. Compare the last
 * ~350 ms to a moving background delayed by 960 ms. Keep separated local
 * maxima only. A steady, previously loud direction need not win. */
static void growth(const State *s, uint8_t ranked[3])
{
    float excess[LOOKS];
    for (int i = 0; i < LOOKS; i++)
        excess[i] = (s->recent[i]-s->background[i])/sqrtf(1+s->background[i]);
    memset(ranked, 0, 3);
    float floor = .5f;
    for (int k = 0; k < 3; k++) {
        int best = -1;
        for (int i = 0; i < LOOKS; i++) {
            if (excess[i] < floor || excess[i] < excess[(i+1)%LOOKS] ||
                excess[i] < excess[(i+LOOKS-1)%LOOKS]) continue;
            int near = 0;
            for (int j = 0; j < k; j++) {
                int d = abs(i+1-ranked[j]);
                if (d < 4 || d > LOOKS-4) near = 1;
            }
            if (!near && (best < 0 || excess[i] > excess[best])) best = i;
        }
        if (best < 0) break;
        ranked[k] = best+1;
        if (!k) floor = fmaxf(floor, excess[best]*.20f);
    }
}

static int process(State *s, const Channel &input, int16_t *output,
                   const int16_t *shadow, int16_t *projected)
{
    float votes[LOOKS] = {};
    for (int k = LOW; k <= HIGH; k++) {
        Band *b = &s->band[k];
        C x[MICS], v[MICS];
        for (int i = 0; i < MICS; i++) x[i] = input.x[i][k];
        if (s->locked < 0) {
            C *old = b->old[s->tick%DELAY];
            for (int i = 0; i < MICS; i++)
                for (int j = 0; j < MICS; j++)
                    b->noise[i][j] += .018f*(old[i]*std::conj(old[j])-b->noise[i][j]);
            memcpy(old, x, sizeof(x));
            // Whiten each band every 128 ms, spreading the solves over
            // eight hops so a single capture deadline never pays for all
            // 189 matrices. Until the delayed window fills, noise is zero.
            if (!s->tick || (s->tick >= DELAY && s->tick%8 == unsigned(k)%8)) design(b);
        }
        if (s->fixed) continue;
        /* Compare the coherent part to total power after whitening.
         * A stationary interferer contributes little new evidence. */
        apply(b, x, v);
        float total = fmaxf(1e-8f, inner(x, v).real());
        for (int a = 0; a < LOOKS; a++) {
            C z = inner(b->plane[a], v);
            float power = (z*std::conj(z)).real()*b->norm[a];
            float fit = power/total;
            if (fit > .3f) votes[a] += (fit-.3f)*log1pf(.1f*power);
        }
    }
    int best = s->locked >= 0 ? s->locked : 0, bearing = 0;
    for (int a = 0; a < LOOKS; a++) {
        s->fast[a] = .91f*s->fast[a]+votes[a];
        s->slow[a] = .975f*s->slow[a]+votes[a];
        if (s->locked < 0) {
            float *old = &s->past[s->tick%DELAY][a];
            s->recent[a] += .045f*(votes[a]-s->recent[a]);
            s->background[a] += .02f*(*old-s->background[a]);
            *old = votes[a];
        }
    }
    for (int a = 0; a < LOOKS; a++) {
        if (s->slow[a] > s->slow[bearing]) bearing = a;
        if (s->fast[a] > s->fast[best]) best = a;
    }
    if (s->locked >= 0) {
        // A distant talker also wins at the edge of a local search. Moving
        // to that edge every 16 ms can walk the beam all the way around.
        // Follow only a nearby peak of the full array, across north too.
        int distance = abs(best-s->locked);
        if (s->fixed || best == s->locked || (distance > 3 && distance < LOOKS-3) ||
            s->fast[best] < 1.01f*s->fast[s->locked]+.5f) {
            s->matches = 0;
        } else {
            if (s->candidate != best) s->matches = 0;
            s->candidate = best;
            if (++s->matches >= 3) {
                s->locked = best;
                s->matches = 0;
            }
        }
        best = s->locked;
    }
    s->rendered = 10*best;
    synthesis(s, input, s->mix.overlap, best, output);
    if (shadow) {
        analysis(s, &s->ref, nullptr, shadow);
        synthesis(s, s->ref, s->ref.overlap, best, projected);
    }
    s->tick++;
    return 10*(s->locked >= 0 ? best : bearing);
}

Spatial::Spatial(const Mic *mics, int count) : state(create(mics,count)) {}
Spatial::Spatial(const Spatial &other) : state(std::make_unique<State>(*other.state)) {}
Spatial::~Spatial() = default;
int Spatial::rendered_angle() const { return state->rendered; }
void Spatial::fixed(int angle) { ::fixed(state.get(),angle); }
void Spatial::lock(int angle) { ::lock(state.get(),angle); }
void Spatial::follow(bool enabled)
{
    if (state->fixed == !enabled) return;
    state->fixed = !enabled;
    state->matches = 0;
}
void Spatial::growth(uint8_t ranked[3]) const { ::growth(state.get(),ranked); }

int Spatial::process(const uint8_t *raw, int16_t *output, const int16_t *shadow,
                     int16_t *projected)
{
    analysis(state.get(), &state->mix, raw, nullptr);
    return ::process(state.get(),state->mix,output,shadow,projected);
}

int Spatial::process_analyzed(const Spatial &discovery, int16_t *output)
{
    return ::process(state.get(),discovery.state->mix,output,nullptr,nullptr);
}
