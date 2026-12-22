/* Native counterpart of tools/wakeword/wakeword_model.py EngineStream. */
#include "model.h"
#include <onnxruntime_c_api.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Model {
    void *library;
    const OrtApi *api;
    OrtEnv *env;
    OrtMemoryInfo *cpu;
    OrtSession *net[3];
    History initial;
};

static void check(Model *m, OrtStatus *error)
{
    if (!error) return;
    fprintf(stderr, "waked: %s\n", m->api->GetErrorMessage(error));
    m->api->ReleaseStatus(error);
    exit(1); /* Never make a decision from partial inference. */
}

static size_t run(Model *m, int index, const char *input, float *data,
                  const int64_t *shape, size_t rank, const char *output,
                  float *dest, size_t capacity)
{
    const OrtApi *a = m->api;
    size_t size = 1, count;
    for (size_t i = 0; i < rank; ++i) size *= shape[i];
    OrtValue *x = NULL, *y = NULL;
    check(m, a->CreateTensorWithDataAsOrtValue(m->cpu, data, size*sizeof(float),
        shape, rank, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &x));
    const OrtValue *inputs[] = {x};
    check(m, a->Run(m->net[index], NULL, &input, inputs, 1, &output, 1, &y));
    OrtTensorTypeAndShapeInfo *info = NULL;
    ONNXTensorElementDataType type;
    check(m, a->GetTensorTypeAndShape(y, &info));
    check(m, a->GetTensorElementType(info, &type));
    check(m, a->GetTensorShapeElementCount(info, &count));
    if (type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || !count || count > capacity ||
        (index == 0 ? count%32 != 0 : count != capacity)) {
        fprintf(stderr, "waked: incompatible tensor for %s\n", output);
        exit(1);
    }
    void *ptr = NULL;
    check(m, a->GetTensorMutableData(y, &ptr));
    memcpy(dest, ptr, count*sizeof(float));
    a->ReleaseTensorTypeAndShapeInfo(info);
    a->ReleaseValue(y);
    a->ReleaseValue(x);
    return count;
}

float model_score(Model *m, History *h, const int16_t pcm[BLOCK])
{
    float audio[OVERLAP+BLOCK], mel[MEL], score = 0;
    int n = h->frames ? OVERLAP : 0;
    memcpy(audio, h->tail, n*sizeof(float));
    for (int i = 0; i < BLOCK; i++) audio[n+i] = pcm[i];
    memcpy(h->tail, audio+n+BLOCK-OVERLAP, sizeof(h->tail));
    size_t bins = run(m, 0, "input", audio, (int64_t[]){1,n+BLOCK}, 2, "output", mel, MEL);
    memmove(h->mel, h->mel+bins, (MEL-bins)*sizeof(float));
    for (size_t i = 0; i < bins; i++) h->mel[MEL-bins+i] = mel[i]/10.f + 2.f;
    memmove(h->features, h->features+96, (EMB-96)*sizeof(float));
    run(m, 1, "input_1", h->mel, (int64_t[]){1,76,32,1}, 4,
        "conv2d_19", h->features+EMB-96, 96);
    run(m, 2, "onnx::Flatten_0", h->features, (int64_t[]){1,16,96}, 3, "13", &score, 1);
    if (h->frames < 6) ++h->frames;
    return h->frames <= 5 || !isfinite(score) ? 0 : fminf(1, fmaxf(0, score));
}

void model_reset(Model *m, History *h)
{
    *h = m->initial;
}

void model_close(Model *m)
{
    const OrtApi *a = m->api;
    for (int i = 0; i < 3; i++) if (m->net[i]) a->ReleaseSession(m->net[i]);
    if (m->cpu) a->ReleaseMemoryInfo(m->cpu);
    if (m->env) a->ReleaseEnv(m->env);
    if (m->library) dlclose(m->library);
    free(m);
}

Model *model_open(const char *library, const char *directory)
{
    Model *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->library = dlopen(library, RTLD_NOW | RTLD_LOCAL);
    const OrtApiBase *(*base)(void) = m->library ? dlsym(m->library, "OrtGetApiBase") : NULL;
    if (!base || !(m->api = base()->GetApi(ORT_API_VERSION))) {
        fprintf(stderr, "waked: cannot load %s with ORT API %d\n", library, ORT_API_VERSION);
        model_close(m);
        return NULL;
    }
    const OrtApi *a = m->api;
    OrtSessionOptions *opts = NULL;
    check(m, a->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "waked", &m->env));
    check(m, a->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &m->cpu));
    check(m, a->CreateSessionOptions(&opts));
    check(m, a->SetIntraOpNumThreads(opts, 1));
    check(m, a->SetInterOpNumThreads(opts, 1));
    check(m, a->AddSessionConfigEntry(opts, "session.intra_op.allow_spinning", "0"));
    check(m, a->AddSessionConfigEntry(opts, "session.inter_op.allow_spinning", "0"));
    check(m, a->DisableCpuMemArena(opts));
    check(m, a->DisableMemPattern(opts));
    check(m, a->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL));
    const char *files[] = {"melspectrogram.onnx", "embedding_model.onnx", "alexa_v0.1.onnx"};
    for (int i = 0; i < 3; i++) {
        char path[1024];
        int n = snprintf(path, sizeof(path), "%s/%s", directory, files[i]);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            a->ReleaseSessionOptions(opts);
            model_close(m);
            return NULL;
        }
        check(m, a->CreateSession(m->env, path, opts, &m->net[i]));
    }
    a->ReleaseSessionOptions(opts);
    History warm = {0};
    for (int i = 0; i < MEL; ++i) warm.mel[i] = m->initial.mel[i] = 1;
    for (int i = 0; i < 16; ++i) model_score(m, &warm, (int16_t[BLOCK]){0});
    memcpy(m->initial.features, warm.features, sizeof(warm.features));
    return m;
}
