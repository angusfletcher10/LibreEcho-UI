/* Native counterpart of tools/wakeword/wakeword_model.py EngineStream. */
#include "model.h"
#include <onnxruntime_c_api.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

class Alexa final : public Model {
public:
    ~Alexa() override;
    bool load(const char *library, const char *directory);
    void reset(History &h) const override { h = initial; }
    float score(History &h, const int16_t pcm[BLOCK]) override;
private:
    void check(OrtStatus *error);
    size_t run(int index, const char *input, float *data, const int64_t *shape,
               size_t rank, const char *output, float *dest, size_t capacity);

    void *library = nullptr;
    const OrtApi *api = nullptr;
    OrtEnv *env = nullptr;
    OrtMemoryInfo *cpu = nullptr;
    OrtSession *net[3] = {};
    History initial = {};
};

void Alexa::check(OrtStatus *error)
{
    if (!error) return;
    fprintf(stderr, "waked: %s\n", api->GetErrorMessage(error));
    api->ReleaseStatus(error);
    exit(1); /* Never make a decision from partial inference. */
}

size_t Alexa::run(int index, const char *input, float *data, const int64_t *shape,
                  size_t rank, const char *output, float *dest, size_t capacity)
{
    const OrtApi *a = api;
    size_t size = 1, count;
    for (size_t i = 0; i < rank; ++i) size *= shape[i];
    OrtValue *x = nullptr, *y = nullptr;
    check(a->CreateTensorWithDataAsOrtValue(cpu, data, size*sizeof(float),
        shape, rank, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &x));
    const OrtValue *inputs[] = {x};
    check(a->Run(net[index], nullptr, &input, inputs, 1, &output, 1, &y));
    OrtTensorTypeAndShapeInfo *info = nullptr;
    ONNXTensorElementDataType type;
    check(a->GetTensorTypeAndShape(y, &info));
    check(a->GetTensorElementType(info, &type));
    check(a->GetTensorShapeElementCount(info, &count));
    if (type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || !count || count > capacity ||
        (index == 0 ? count%32 != 0 : count != capacity)) {
        fprintf(stderr, "waked: incompatible tensor for %s\n", output);
        exit(1);
    }
    void *ptr = nullptr;
    check(a->GetTensorMutableData(y, &ptr));
    memcpy(dest, ptr, count*sizeof(float));
    a->ReleaseTensorTypeAndShapeInfo(info);
    a->ReleaseValue(y);
    a->ReleaseValue(x);
    return count;
}

float Alexa::score(History &h, const int16_t pcm[BLOCK])
{
    float audio[OVERLAP+BLOCK], mel[MEL], score = 0;
    int n = h.frames ? OVERLAP : 0;
    memcpy(audio, h.tail, n*sizeof(float));
    for (int i = 0; i < BLOCK; i++) audio[n+i] = pcm[i];
    memcpy(h.tail, audio+n+BLOCK-OVERLAP, sizeof(h.tail));
    const int64_t samples[] = {1,n+BLOCK}, image[] = {1,76,32,1}, window[] = {1,16,96};
    size_t bins = run(0, "input", audio, samples, 2, "output", mel, MEL);
    memmove(h.mel, h.mel+bins, (MEL-bins)*sizeof(float));
    for (size_t i = 0; i < bins; i++) h.mel[MEL-bins+i] = mel[i]/10.f + 2.f;
    memmove(h.features, h.features+96, (EMB-96)*sizeof(float));
    run(1, "input_1", h.mel, image, 4, "conv2d_19", h.features+EMB-96, 96);
    run(2, "onnx::Flatten_0", h.features, window, 3, "13", &score, 1);
    if (h.frames < 6) ++h.frames;
    return h.frames <= 5 || !isfinite(score) ? 0 : fminf(1, fmaxf(0, score));
}

Alexa::~Alexa()
{
    if (!api) {
        if (library) dlclose(library);
        return;
    }
    for (int i = 0; i < 3; i++) if (net[i]) api->ReleaseSession(net[i]);
    if (cpu) api->ReleaseMemoryInfo(cpu);
    if (env) api->ReleaseEnv(env);
    if (library) dlclose(library);
}

bool Alexa::load(const char *file, const char *directory)
{
    library = dlopen(file, RTLD_NOW | RTLD_LOCAL);
    using Base = const OrtApiBase *(*)(void);
    Base base = library ? reinterpret_cast<Base>(dlsym(library, "OrtGetApiBase")) : nullptr;
    if (!base || !(api = base()->GetApi(ORT_API_VERSION))) {
        fprintf(stderr, "waked: cannot load %s with ORT API %d\n", file, ORT_API_VERSION);
        return false;
    }
    const OrtApi *a = api;
    OrtSessionOptions *opts = nullptr;
    check(a->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "waked", &env));
    check(a->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &cpu));
    check(a->CreateSessionOptions(&opts));
    check(a->SetIntraOpNumThreads(opts, 1));
    check(a->SetInterOpNumThreads(opts, 1));
    check(a->AddSessionConfigEntry(opts, "session.intra_op.allow_spinning", "0"));
    check(a->AddSessionConfigEntry(opts, "session.inter_op.allow_spinning", "0"));
    check(a->DisableCpuMemArena(opts));
    check(a->DisableMemPattern(opts));
    check(a->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL));
    const char *files[] = {"melspectrogram.onnx", "embedding_model.onnx", "alexa_v0.1.onnx"};
    for (int i = 0; i < 3; i++) {
        char path[1024];
        int n = snprintf(path, sizeof(path), "%s/%s", directory, files[i]);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            a->ReleaseSessionOptions(opts);
            return false;
        }
        check(a->CreateSession(env, path, opts, &net[i]));
    }
    a->ReleaseSessionOptions(opts);
    /* Settle the embedding history on silence once, for every later stream. */
    History warm = {};
    const int16_t silence[BLOCK] = {};
    for (int i = 0; i < MEL; ++i) warm.mel[i] = initial.mel[i] = 1;
    for (int i = 0; i < 16; ++i) score(warm, silence);
    memcpy(initial.features, warm.features, sizeof(warm.features));
    return true;
}

}

std::unique_ptr<Model> model_open(const char *library, const char *directory)
{
    auto model = std::make_unique<Alexa>();
    if (!model->load(library, directory)) return nullptr;
    return model;
}
