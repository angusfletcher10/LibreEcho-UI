/*
 * openWakeWord detector on ExecuTorch with the XNNPACK delegate.
 *
 * The block schedule, scaling and history handling are the same as the ONNX
 * Runtime engine this replaces (wake_engine_onnx.cpp, kept for the host
 * voice-e2e harness): 1280-sample blocks with 480 samples of overlap, mel
 * output scaled by x/10 + 2 into a 76x32 history, one 96-value embedding per
 * block into a 16x96 history, warm-up on silence, and the first five scores
 * after start suppressed.
 *
 * The two feature graphs (melspectrogram and embedding) never change between
 * models, so their ExecuTorch programs are linked into the binary (see
 * wake_features.S).  A model folder must still carry the stock feature ONNX
 * files, checked by hash, so a folder built for different features is refused
 * and waked falls back to stock rather than scoring against the wrong
 * features.  The word classifier is read from the folder's ONNX file and run
 * by WakeClassifier, so owner-trained models keep working unchanged.
 */
#ifdef LE_WAKE_DUAL_ENGINE
#include "wake_engine_et_symbols.h"
#endif
#include "wake_engine.h"
#include "wake_classifier.h"
#include "wake_mel.h"

extern "C" {
#include "le_sha256.h"
}

#include <executorch/extension/data_loader/buffer_data_loader.h>
#include <executorch/extension/module/module.h>
#include <executorch/extension/tensor/tensor.h>
#include <executorch/extension/threadpool/threadpool.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
extern const unsigned char le_wake_mel_pte[];
extern const unsigned char le_wake_mel_pte_end[];
extern const unsigned char le_wake_embedding_pte[];
extern const unsigned char le_wake_embedding_pte_end[];
}

namespace {

using executorch::extension::BufferDataLoader;
using executorch::extension::Module;
using executorch::extension::from_blob;

constexpr std::size_t kBlockSamples = 1280;
constexpr std::size_t kOverlapSamples = 480;
constexpr std::size_t kMelInputSamples = kOverlapSamples + kBlockSamples;
using wake_mel::kMelOutputFrames;
using wake_mel::kMelBins;
constexpr std::size_t kMelFrames = 76;

constexpr std::size_t kFeatureFrames = 16;
constexpr std::size_t kFeatureBins = 96;

/* openWakeWord v0.5.1 feature models, as pinned by the build inputs. */
constexpr const char *kStockMelSha256 =
    "ba2b0e0f8b7b875369a2c89cb13360ff53bac436f2895cced9f479fa65eb176f";
constexpr const char *kStockEmbeddingSha256 =
    "70d164290c1d095d1d4ee149bc5e00543250a7316b59f31d056cff7bd3075c1f";

std::string model_path(const char *directory, const char *filename)
{
    std::string path(directory ? directory : "");

    if (!path.empty() && path.back() != '/')
        path.push_back('/');
    path += filename;
    return path;
}

void require_stock_features(const char *directory, const char *filename,
                            const char *expected)
{
    const std::string path = model_path(directory, filename);
    std::ifstream file(path, std::ios::binary);
    le_sha256 context;
    char digest[65];
    std::array<char, 16384> buffer;

    if (!file)
        throw std::runtime_error("unable to open " + path);
    sha256_init(&context);
    while (file) {
        file.read(buffer.data(), buffer.size());
        if (file.gcount() > 0)
            sha256_update(&context,
                          reinterpret_cast<const unsigned char *>(buffer.data()),
                          static_cast<std::size_t>(file.gcount()));
    }
    sha256_final(&context, digest, sizeof(digest));
    if (std::strcmp(digest, expected) != 0)
        throw std::runtime_error(
            path + " is not the stock openWakeWord feature model");
}

std::unique_ptr<Module> load(const unsigned char *start,
                             const unsigned char *end, const char *name)
{
    std::unique_ptr<Module> module(new Module(
        std::unique_ptr<executorch::runtime::DataLoader>(
            new BufferDataLoader(start, static_cast<std::size_t>(end - start)))));

    if (module->load_method("forward") != executorch::runtime::Error::Ok)
        throw std::runtime_error(std::string("unable to load ") + name);
    return module;
}

const float *run(Module &module, float *data,
                 std::vector<executorch::aten::SizesType> shape,
                 std::size_t expected)
{
    auto input = from_blob(data, std::move(shape));
    auto result = module.forward(input);

    if (!result.ok())
        throw std::runtime_error("inference failed");
    const auto &tensor = result.get()[0].toTensor();
    if (static_cast<std::size_t>(tensor.numel()) != expected)
        throw std::runtime_error("unexpected output shape");
    return tensor.const_data_ptr<float>();
}

class WakeEngine {
public:
    WakeEngine(const char *directory, unsigned int threads,
               const char *second_classifier)
    {
        const unsigned int count = threads >= 1 && threads <= 4 ? threads : 1;

        require_stock_features(directory, "melspectrogram.onnx",
                               kStockMelSha256);
        require_stock_features(directory, "embedding_model.onnx",
                               kStockEmbeddingSha256);
        /* XNNPACK runs on the process-wide pthreadpool; with one thread the
         * work stays on the calling (inference) thread.  Idle pool workers
         * block rather than spin.  The resize call is marked experimental in
         * ExecuTorch 1.6 but is the only way to size the shared pool once. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        executorch::extension::threadpool::get_threadpool()
            ->_unsafe_reset_threadpool(count);
#pragma GCC diagnostic pop
        mel_ = load(le_wake_mel_pte, le_wake_mel_pte_end, "mel program");
        embedding_ = load(le_wake_embedding_pte, le_wake_embedding_pte_end,
                          "embedding program");
        classifier_.reset(new libreecho::WakeClassifier(
            model_path(directory, "alexa_v0.1.onnx"),
            kFeatureFrames * kFeatureBins));
        if (second_classifier) {
            try {
                second_classifier_.reset(new libreecho::WakeClassifier(
                    second_classifier, kFeatureFrames * kFeatureBins));
            } catch (const std::exception &error) {
                std::fprintf(stderr, "wake: second word not loaded: %s\n",
                             error.what());
            }
        }
        mel_history_.fill(1.0f);
        feature_history_.fill(0.0f);
        accumulated_.fill(0);
        overlap_.fill(0);
        prime_and_warm();
    }

    std::size_t WordCount() const
    {
        return second_classifier_ ? 2 : 1;
    }

    int Feed(const int16_t *samples, std::size_t count,
             float *scores, std::size_t score_slots, int *new_score)
    {
        std::size_t offset = 0;

        if (!samples || !scores || !new_score || score_slots == 0)
            return -1;
        for (std::size_t i = 0; i < score_slots; ++i)
            scores[i] = 0.0f;
        *new_score = 0;
        while (offset < count) {
            const std::size_t available =
                kBlockSamples - accumulated_count_;
            const std::size_t copying =
                std::min(available, count - offset);

            std::memcpy(accumulated_.data() + accumulated_count_,
                        samples + offset, copying * sizeof(samples[0]));
            accumulated_count_ += copying;
            offset += copying;
            if (accumulated_count_ == kBlockSamples) {
                ProcessBlock(accumulated_.data(), true, scores,
                             score_slots);
                accumulated_count_ = 0;
                *new_score = 1;
            }
        }
        return 0;
    }

    unsigned int LastInferenceUs() const
    {
        return last_inference_us_;
    }

private:
    void ProcessBlock(const int16_t *block, bool suppress_startup,
                      float *scores, std::size_t score_slots)
    {
        const auto started = std::chrono::steady_clock::now();
        const bool first = overlap_count_ == 0;

        std::array<float, 2> word_scores{0.0f, 0.0f};

        /* Before any overlap exists the window starts with zeros. */
        for (std::size_t i = 0; i < kOverlapSamples; ++i)
            audio_[i] = first ? 0.0f : static_cast<float>(overlap_[i]);
        for (std::size_t i = 0; i < kBlockSamples; ++i)
            audio_[kOverlapSamples + i] = static_cast<float>(block[i]);

        const float *mel = run(
            *mel_, audio_.data(),
            {1, 1, static_cast<executorch::aten::SizesType>(kMelInputSamples)},
            kMelOutputFrames * kMelBins);
        const auto frames = wake_scale_mel(mel, first, mel_output_.data());
        AppendMel(mel_output_.data(), frames);

        /* The program may write into its input buffer; give it a copy. */
        embedding_input_ = mel_history_;
        AppendFeature(run(*embedding_, embedding_input_.data(),
                          {1, static_cast<executorch::aten::SizesType>(kMelFrames),
                           static_cast<executorch::aten::SizesType>(kMelBins), 1},
                          kFeatureBins));

        if (feature_count_ >= kFeatureFrames) {
            word_scores[0] = classifier_->Run(feature_history_.data());
            if (second_classifier_)
                word_scores[1] = second_classifier_->Run(feature_history_.data());
        }

        std::copy(block + kBlockSamples - kOverlapSamples,
                  block + kBlockSamples, overlap_.begin());
        overlap_count_ = kOverlapSamples;
        if (suppress_startup && prediction_count_++ < 5)
            word_scores.fill(0.0f);
        const auto elapsed = std::chrono::duration_cast<
            std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started);
        last_inference_us_ =
            static_cast<unsigned int>(elapsed.count());
        for (std::size_t i = 0; i < score_slots && i < word_scores.size(); ++i)
            scores[i] = std::max(0.0f, std::min(1.0f, word_scores[i]));
    }

    void AppendMel(const float *frames, std::size_t count)
    {
        if (count >= kMelFrames) {
            std::memcpy(
                mel_history_.data(),
                frames + (count - kMelFrames) * kMelBins,
                mel_history_.size() * sizeof(float));
            return;
        }
        const std::size_t retained = kMelFrames - count;
        std::memmove(
            mel_history_.data(),
            mel_history_.data() + count * kMelBins,
            retained * kMelBins * sizeof(float));
        std::memcpy(
            mel_history_.data() + retained * kMelBins,
            frames, count * kMelBins * sizeof(float));
    }

    void AppendFeature(const float *feature)
    {
        std::memmove(
            feature_history_.data(),
            feature_history_.data() + kFeatureBins,
            (kFeatureFrames - 1) * kFeatureBins * sizeof(float));
        std::memcpy(
            feature_history_.data() +
                (kFeatureFrames - 1) * kFeatureBins,
            feature, kFeatureBins * sizeof(float));
        if (feature_count_ < kFeatureFrames)
            ++feature_count_;
    }

    void prime_and_warm()
    {
        std::array<int16_t, kBlockSamples> silence{};
        std::array<float, 2> warm_scores{};

        /* Same warm-up as the ONNX engine: fault in every graph and set a
         * neutral feature history before the first real block. */
        for (std::size_t i = 0; i < kFeatureFrames; ++i)
            ProcessBlock(silence.data(), false, warm_scores.data(),
                         warm_scores.size());
        mel_history_.fill(1.0f);
        accumulated_.fill(0);
        overlap_.fill(0);
        accumulated_count_ = 0;
        overlap_count_ = 0;
        prediction_count_ = 0;
        last_inference_us_ = 0;
    }

    std::unique_ptr<Module> mel_;
    std::unique_ptr<Module> embedding_;
    std::unique_ptr<libreecho::WakeClassifier> classifier_;
    std::unique_ptr<libreecho::WakeClassifier> second_classifier_;
    std::array<float, kMelInputSamples> audio_{};
    std::array<float, kMelOutputFrames * kMelBins> mel_output_{};
    std::array<int16_t, kBlockSamples> accumulated_{};
    std::array<int16_t, kOverlapSamples> overlap_{};
    std::array<float, kMelFrames * kMelBins> mel_history_{};
    std::array<float, kMelFrames * kMelBins> embedding_input_{};
    std::array<float, kFeatureFrames * kFeatureBins> feature_history_{};
    std::size_t accumulated_count_ = 0;
    std::size_t overlap_count_ = 0;
    std::size_t feature_count_ = 0;
    unsigned int prediction_count_ = 0;
    unsigned int last_inference_us_ = 0;
};

}  // namespace

struct le_wake_engine {
    std::unique_ptr<WakeEngine> implementation;
};

extern "C" struct le_wake_engine *
le_wake_engine_create_words(const char *model_directory,
                            unsigned int threads,
                            const char *second_classifier)
{
    try {
        std::unique_ptr<le_wake_engine> engine(new le_wake_engine);
        engine->implementation.reset(
            new WakeEngine(model_directory, threads, second_classifier));
        return engine.release();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "wake engine initialization failed: %s\n",
                     error.what());
        return nullptr;
    }
}

extern "C" struct le_wake_engine *
le_wake_engine_create(const char *model_directory, unsigned int threads)
{
    return le_wake_engine_create_words(model_directory, threads, nullptr);
}

extern "C" size_t le_wake_engine_word_count(const struct le_wake_engine *engine)
{
    return engine && engine->implementation
        ? engine->implementation->WordCount() : 0;
}

extern "C" int le_wake_engine_feed_words(struct le_wake_engine *engine,
                                         const int16_t *samples,
                                         size_t count,
                                         float *scores,
                                         size_t score_slots,
                                         int *new_score)
{
    if (!engine || !engine->implementation)
        return -1;
    try {
        return engine->implementation->Feed(
            samples, count, scores, score_slots, new_score);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "wake engine inference failed: %s\n",
                     error.what());
        return -1;
    }
}

extern "C" int le_wake_engine_feed(struct le_wake_engine *engine,
                                   const int16_t *samples,
                                   size_t count,
                                   float *score,
                                   int *new_score)
{
    return le_wake_engine_feed_words(
        engine, samples, count, score, 1, new_score);
}

extern "C" unsigned int le_wake_engine_last_inference_us(
    const struct le_wake_engine *engine)
{
    return engine && engine->implementation
        ? engine->implementation->LastInferenceUs() : 0;
}

extern "C" void le_wake_engine_destroy(struct le_wake_engine *engine)
{
    delete engine;
}
