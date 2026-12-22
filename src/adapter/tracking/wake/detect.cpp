#include "detect.h"
#include <algorithm>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

constexpr int HOP = LISTENER_HOP, MERGE = 2*BLOCK, RECENT = 5*BLOCK, COOLDOWN = 28000;
static_assert(BLOCK % HOP == 0, "a model block holds whole hops");

Detector::Detector(Model &model, Hold hold, bool use_priority)
    : model(model), priority(use_priority ? std::make_unique<Priority>(model) : nullptr),
      hybrid(use_priority ? nullptr : std::make_unique<Hybrid>(model)), hold(std::move(hold))
{
    model.reset(history);
}

void Detector::backlog(unsigned queued_hops)
{
    /* One normal 80 ms inference can queue five packets. At eight
     * waiting hops (128 ms) reserve the next 400 ms for discovery. */
    if (priority) priority->budget(queued_hops);
    if (queued_hops < 8) return;
    if (priority) priority->pause();
    else hybrid->pause();
}

/* Ten millisecond energy gate with 20 ms attack and 200 ms release.
 * Start at the measured idle floor even when a track opens mid-syllable. */
int Detector::voice(Evidence &e, const int16_t pcm[BLOCK])
{
    int active = 0;
    for (int i = 0; i < BLOCK; i += 160) {
        uint64_t power = 0;
        for (int j = i; j < i+160; j++) {
            int x = pcm[j];
            power += x*x;
        }
        power /= 160;
        if (e.noise < 16*16) e.noise = 16*16;
        if (power > 6*e.noise) {
            if (e.speech_run < 2) ++e.speech_run;
            if (e.speech_run == 2) e.hang = 21;
        } else {
            e.speech_run = 0;
            if (e.hang) --e.hang;
            if (!e.hang) e.noise = (e.noise*31+power)/32;
        }
        active |= e.hang > 0;
    }
    return active;
}

/* Both streams follow the same absolute 80 ms grid. Never let a single
 * high classifier score, or support on the other stream, trigger. */
void Detector::consider(Evidence &e, const int16_t pcm[BLOCK], uint64_t end, int angle,
                        float score, uint64_t now, Hit &best)
{
    e.last[0] = e.last[1];
    e.last[1] = e.last[2];
    e.last[2] = Hit{score, voice(e, pcm), e.id, angle, end};
    int support = 0;
    Hit peak = {};
    for (int i = 0; i < 3; i++) {
        support += e.last[i].score >= .20f;
        if (e.last[i].score > peak.score) peak = e.last[i];
    }
    if (peak.score >= .55f && support >= 2 && peak.speech &&
        peak.sample >= lockout && now-peak.sample <= RECENT && peak.score > best.score)
        best = peak;
}

static bool contains(const Listener &p, int id)
{
    for (int i = 0; i < p.count; i++) if (p.id[i] == id) return true;
    return false;
}

Detection Detector::decide(const Listener &p, uint64_t now)
{
    /* Discovery wins coincident hits. It never fabricates an ID: take
     * one only when exactly one tracked source lies within 20 degrees. */
    Hit hit = isolated;
    const char *path = "source";
    if (discovered.score) {
        hit = discovered;
        path = "spatial";
        for (int i = 0; i < p.count; i++) {
            if (bearing_gap(hit.angle, p.angle[i]) > 20) continue;
            if (hit.id) { hit.id = 0; break; }
            hit.id = p.id[i];
        }
    }
    /* Growth can never wake or change the winner here. Report the rank
     * of the rising direction that agrees with it. */
    int rank = 0;
    for (int j = 0; j < 3 && growth[j]; j++) {
        if (bearing_gap(hit.angle, 10*(growth[j]-1)) > 20) continue;
        rank = j+1;
        break;
    }
    lockout = hit.sample+COOLDOWN;
    deadline = 0;
    isolated = discovered = Hit{};
    return Detection{hit.sample, now, path, hit.id, hit.angle, rank, false, hit.score};
}

std::optional<Detection> Detector::feed(const Listener &p)
{
    sample = p.sample;
    if (p.call != CALL_IDLE) {
        if (!conversation) {
            // Finish any outstanding job without accepting its result.
            if (hybrid) hybrid->reset();
            if (priority) priority->reset();
            pending = guarded = false;
            deadline = 0;
            isolated = discovered = Hit{};
            discovery = source = Evidence{};
            for (auto &e : tracks) e = Evidence{};
            model.reset(history);
            conversation = true;
        }
        return std::nullopt;
    }
    // Skip the partial block and the lookahead hop from the conversation.
    // Start collecting fresh isolated PCM on the next aligned boundary.
    if (conversation) {
        if (p.sample%BLOCK) return std::nullopt;
        conversation = false;
        if (priority) priority->append(p);
        else hybrid->push(p);
        return std::nullopt;
    }
    uint64_t now = p.sample+HOP;
    int calls = 0;
    if (priority) {
        priority->retire(p);
        if (p.sample && p.sample%BLOCK == 0) {
            calls = priority->prepare(p);
            guarded = calls < 0;
            if (guarded) ++counts.guarded;
        }
    }
    /* Discovery has one extra hop of lookahead, so this packet carries
     * the hop before its sample clock. */
    if (p.sample) {
        memcpy(block+(p.sample-HOP)%BLOCK, p.discovery, sizeof(p.discovery));
        if (p.sample%BLOCK == 0) {
            ++counts.discovery;
            float score = model.score(history, block);
            consider(discovery, block, p.sample, p.bearing, score, now, discovered);
        }
    }
    /* The packet's complete ID list is authoritative, including removals.
     * Slot order can change while a track lives. */
    if (isolated.id && !contains(p, isolated.id)) isolated.id = 0;
    if (priority) {
        if (calls > 0) {
            priority->finish();
            counts.extra += calls;
            for (int lane=0; lane<Priority::LANES; ++lane) {
                const auto &job = priority->turn().jobs[lane];
                if (!job.calls) continue;
                Evidence &e = tracks[job.slot];
                if (job.fresh) {
                    e = Evidence{};
                    e.id = job.id;
                    ++counts.starts;
                }
                for (int i=0; i<job.calls; ++i) {
                    const auto &b = priority->result(lane,i);
                    uint64_t end = p.sample-(job.calls-i-1)*BLOCK;
                    consider(e,b.pcm,end,b.angle,b.score,now,isolated);
                }
            }
        }
        priority->append(p);
    } else {
        if (!contains(p, source.id)) source.id = 0;
        /* The selected source was scored concurrently. Collect it on the
         * matching discovery block, then submit the block that just ended. */
        if (pending) {
            const Assist &a = hybrid->finish();
            if (a.fresh || source.id != a.id) {
                source = Evidence{};
                source.id = a.id;
                ++counts.starts;
            }
            if (contains(p, a.id))
                consider(source, a.pcm, p.sample, a.angle, a.score, now, isolated);
        }
        int submission = hybrid->push(p);
        pending = submission > 0;
        if ((p.sample+HOP)%BLOCK == 0) guarded = submission < 0;
        counts.guarded += submission < 0;
        counts.extra += pending;
    }
    /* Wait 160 ms after the first accepted hit so both streams can report. */
    if (!deadline && (isolated.score || discovered.score)) {
        memcpy(growth, p.growth, sizeof(growth));
        deadline = now+MERGE;
    }
    if (!deadline || now < deadline) return std::nullopt;
    return decide(p, now);
}

/* A snapshot for the Mac monitor. The listener never serializes audio. */
DetectorTrace Detector::trace() const
{
    auto window = [](const Evidence &e) {
        ScoreWindow result = {};
        result.id = e.id;
        result.score = e.last[2].score;
        for (const Hit &h : e.last) {
            result.support += h.score >= .20f;
            if (h.score > result.peak) {
                result.peak = h.score;
                result.speech = h.speech;
            }
        }
        return result;
    };
    DetectorTrace t = {};
    t.sample = sample;
    t.conversation = conversation;
    t.scored = sample && discovery.last[2].sample == sample;
    t.discovery = window(discovery);
    t.decide = deadline;
    t.lockout = lockout;
    t.priority = bool(priority);
    t.guarded = guarded;
    if (priority) {
        const auto &turn = priority->turn();
        for (int lane=0; lane<Priority::LANES; ++lane) {
            const auto &job = turn.jobs[lane];
            if (!job.calls) continue;
            auto &out = lane ? t.second : t.source;
            out = window(tracks[job.slot]);
            out->calls = job.calls;
            out->skipped = job.skipped;
            out->hold = job.hold;
            t.calls += job.calls;
            t.skipped += job.skipped;
            t.hold = std::max(t.hold,job.hold);
        }
        t.count = turn.count;
        for (int i=0; i<t.count; ++i) t.candidates[i] = turn.candidates[i];
    } else if (t.sample && source.last[2].sample == t.sample) {
        t.source = window(source);
        t.source->calls = t.calls = 1;
    }
    return t;
}

std::string detection_json(const Detection &wake)
{
    char id[16] = "null", line[256];
    if (wake.source_id) snprintf(id, sizeof(id), "%d", wake.source_id);
    snprintf(line, sizeof(line), "{\"type\":\"wake\",\"sample\":%" PRIu64
        ",\"emitted_sample\":%" PRIu64 ",\"path\":\"%s\",\"source_id\":%s,"
        "\"azimuth_deg\":%d,\"confidence\":%.6f,\"growth_rank\":%d,\"held\":%s}\n",
        wake.sample, wake.emitted, wake.path, id, wake.angle, wake.confidence,
        wake.growth_rank, wake.held ? "true" : "false");
    return line;
}
