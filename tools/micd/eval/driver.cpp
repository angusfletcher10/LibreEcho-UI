/* Test-only bridge. No parameters, steering or detector state are shared
 * between implementations. Source files are compiled from their own trees. */
#include "beam.cpp"
extern "C" {
#include "ar_pipeline.h"
#include "ar_io.h"
}

static_assert(HOP == 2*AR_HOP && RATE == AR_RATE && MICS == AR_MICS, "array mismatch");

struct Result {
    /* [engine][target followed by four slots][track ID, degrees] */
    float tracks[2][5][2];
    /* [Codex filtered, linear, Claude default, MVDR][mixture, wanted]
     * In the separate no-wake pass, [source slot][engine]. */
    int16_t audio[4][2][HOP];
    int16_t source_stem[4][2][HOP];
};

/* Apply micd's frozen linear weights and the exact mask learned on the
 * mixture to one isolated input. No localisation or tracking on the stem.
 * The mixture-as-stem control verifies this against the actual audio path. */
static void project(const State *b, State *ref, const int16_t *stem,
                    const Frame *f, Result *r, int sources)
{
    for (int m = 0; m < MICS; ++m) {
        for (int i = 0; i < HOP; ++i) {
            float x = stem[i*MICS+m]/32768.f;
            ref->spectrum[m][i] = ref->input[m][i]*b->win[i];
            ref->spectrum[m][i+HOP] = x*b->win[i+HOP];
            ref->input[m][i] = x;
        }
        fft(b,ref->spectrum[m],0);
    }
    for (int s = 0; s < TRACKS; ++s) {
        int d = f->bearing[s], rivals[2], n = 0;
        C linear[N] = {}, filtered[N] = {};
        int16_t scratch[HOP];
        if (d >= 0) {
            for (int j = 0; j < TRACKS; ++j)
                if (j != s && f->bearing[j] >= 0 && b->track[j].missed < 16 &&
                    fabsf(delta(d,f->bearing[j])) >= 6)
                    rivals[n++] = f->bearing[j];
            for (int k = 1; k < HOP; ++k) {
                C w[MICS];
                weights(b->steering[d][k],
                        n && k >= 8 ? b->steering[rivals[0]][k] : nullptr,
                        n == 2 && k >= 8 ? b->steering[rivals[1]][k] : nullptr,
                        MICS,w);
                for (int m = 0; m < MICS; ++m)
                    linear[k] += std::conj(w[m])*ref->spectrum[m][k];
                filtered[k] = linear[k]*b->mask[s][k];
            }
        }
        int16_t *out = scratch;
        if (r && sources) out = r->source_stem[s][0];
        else if (r && s == f->target) out = r->audio[0][1];
        synth(ref,s,filtered,out);
        synth(ref,s+TRACKS,linear,s == f->target && r ? r->audio[1][1] : scratch);
    }
}

/* Return the same 16 ms observation grid for both cores. For each core,
 * remove the initial overlap-add latency and crop the incomplete tail.
 * Each receives the same timestamp after consuming exactly 'delivery'
 * samples. Bearing and clean speech are never provided to either tracker. */
extern "C" int run_core(int engine, const uint8_t *raw, const int16_t *stem, int samples,
                        int wake, int delivery, Result *results)
{
    if (samples % HOP || delivery % HOP || delivery < wake) return -1;
    if (engine == 0) {
        Mic mics[MICS];
        for (int m = 0; m < MICS; ++m) {
            double angle = (150+60*m)*AR_PI/180;
            float radius = m == 6 ? 0 : 36;
            mics[m] = Mic{m,radius*sinf(angle),radius*cosf(angle),1};
        }
        std::unique_ptr<State> mixture = create(mics,MICS), isolated;
        if (stem) isolated = create(mics,MICS);
        State *b = mixture.get(), *ref = isolated.get();
        for (int pos = 0; pos < samples; pos += HOP) {
            Frame f;
            Audio a;
            Wake marker = {wake,-1};
            process(b,raw+STRIDE*pos,HOP,pos+HOP == delivery ? &marker : nullptr,&f,&a);
            Result *r = pos ? &results[pos/HOP-1] : nullptr;
            if (stem) project(b,ref,stem+MICS*pos,&f,r,!wake);
            if (!r) continue;
            for (int s = 0; s < TRACKS; ++s) {
                if (f.bearing[s] < 0) continue;
                float *t = r->tracks[0][s+1];
                t[0] = f.id[s];
                t[1] = f.bearing[s]*5;
                if (s == f.target) memcpy(r->tracks[0][0],t,2*sizeof(float));
            }
            if (wake) {
                memcpy(r->audio[0][0],a.focus,sizeof(a.focus));
                memcpy(r->audio[1][0],a.linear,sizeof(a.linear));
            } else {
                for (int s = 0; s < TRACKS; ++s)
                    memcpy(r->audio[s][0],a.source[s],sizeof(a.source[s]));
            }
        }
    } else {
        struct ar_pipeline_config config;
        ar_pipeline_config_default(&config);
        config.shadows = stem != nullptr;
        struct ar_pipeline *p = ar_pipeline_create(&config);
        if (!p) return -1;
        for (int pos = 0; pos < samples; pos += AR_HOP) {
            struct ar_hop_out a;
            float in[MICS][AR_HOP], shadow[1][MICS][AR_HOP];
            for (int m = 0; m < MICS; ++m) {
                for (int i = 0; i < AR_HOP; ++i) {
                    in[m][i] = ar_raw_sample(raw+(pos+i)*STRIDE,m);
                    if (stem) shadow[0][m][i] = stem[(pos+i)*MICS+m];
                }
            }
            if (wake && pos == delivery) ar_pipeline_wake(p,(delivery-wake)/AR_HOP);
            ar_pipeline_hop(p,in,stem ? shadow : nullptr,&a);
            int sample = pos-AR_HOP;
            if (sample < 0 || sample >= samples-HOP) continue;
            Result *r = &results[sample/HOP];
            int off = sample%HOP;
            if (!off) {
                for (int s = 0; s < AR_MAX_TRACKS; ++s) {
                    float *t = r->tracks[1][s+1];
                    t[0] = a.tracks[s].id;
                    t[1] = a.tracks[s].azimuth_deg;
                    if (t[0] && a.tracks[s].id == a.target_id)
                        memcpy(r->tracks[1][0],t,2*sizeof(float));
                }
            }
            for (int i = 0; i < AR_HOP; ++i) {
                if (!wake) {
                    for (int s = 0; s < AR_MAX_TRACKS; ++s) {
                        /* A 16 ms packet cannot carry two speaker IDs for a
                         * single slot. Never attach a replacement's second
                         * 8 ms to the previous speaker's wake history. */
                        if (off && r->tracks[1][s+1][0] != a.tracks[s].id) continue;
                        r->audio[s][1][off+i] = ar_clip16(a.tap[AR_TAP_SOURCE0+s][i]);
                        if (stem)
                            r->source_stem[s][1][off+i] = ar_clip16(a.shadow_tap[0][AR_TAP_SOURCE0+s][i]);
                    }
                    continue;
                }
                for (int j = 0; j < 2; ++j) {
                    int tap = j ? AR_TAP_TARGET_MVDR : AR_TAP_TARGET_NULL;
                    r->audio[2+j][0][off+i] = ar_clip16(a.tap[tap][i]);
                    if (stem)
                        r->audio[2+j][1][off+i] = ar_clip16(a.shadow_tap[0][tap][i]);
                }
            }
        }
        ar_pipeline_destroy(p);
    }
    return 0;
}
