/*
 * WakeClassifier reads the openWakeWord word classifier straight from its ONNX
 * file.  These tests build small ONNX files by hand (so no model or protobuf
 * library is needed) and check the arithmetic against a direct evaluation,
 * plus the refusals that make waked fall back to the stock model.
 */
#include "wake_classifier.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Bytes = std::string;

Bytes varint(std::uint64_t value)
{
    Bytes out;
    do {
        unsigned char byte = value & 0x7FU;
        value >>= 7;
        if (value)
            byte |= 0x80U;
        out.push_back(static_cast<char>(byte));
    } while (value);
    return out;
}

Bytes key(unsigned int field, unsigned int wire)
{
    return varint((static_cast<std::uint64_t>(field) << 3) | wire);
}

Bytes bytes_field(unsigned int field, const Bytes &payload)
{
    return key(field, 2) + varint(payload.size()) + payload;
}

Bytes int_field(unsigned int field, std::uint64_t value)
{
    return key(field, 0) + varint(value);
}

Bytes float_field(unsigned int field, float value)
{
    Bytes out = key(field, 5);
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<char>((bits >> (8 * i)) & 0xFFU));
    return out;
}

Bytes tensor(const std::string &name, std::vector<std::int64_t> dims,
             const std::vector<float> &values, int data_type = 1)
{
    Bytes out;
    Bytes raw;
    for (std::int64_t dim : dims)
        out += int_field(1, static_cast<std::uint64_t>(dim));
    out += int_field(2, static_cast<std::uint64_t>(data_type));
    out += bytes_field(8, name);
    for (float value : values) {
        std::uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        for (int i = 0; i < 4; ++i)
            raw.push_back(static_cast<char>((bits >> (8 * i)) & 0xFFU));
    }
    out += bytes_field(9, raw);
    return out;
}

Bytes attribute_int(const std::string &name, std::int64_t value)
{
    return bytes_field(5, bytes_field(1, name) +
                              int_field(3, static_cast<std::uint64_t>(value)));
}

Bytes attribute_float(const std::string &name, float value)
{
    return bytes_field(5, bytes_field(1, name) + float_field(2, value));
}

Bytes node(const std::string &op, std::vector<std::string> inputs,
           const std::string &output, const Bytes &attributes = Bytes())
{
    Bytes out;
    for (const std::string &input : inputs)
        out += bytes_field(1, input);
    out += bytes_field(2, output);
    out += bytes_field(4, op);
    out += attributes;
    return bytes_field(1, out);
}

Bytes value_info(unsigned int field, const std::string &name)
{
    return bytes_field(field, bytes_field(1, name));
}

Bytes model(const Bytes &graph_body)
{
    return int_field(1, 8) + bytes_field(7, graph_body);
}

std::string write(const Bytes &contents, const char *name)
{
    const char *tmp = std::getenv("TMPDIR");
    std::string path = std::string(tmp && *tmp ? tmp : "/tmp") +
                       "/le-wake-classifier-" + name + ".onnx";
    std::FILE *file = std::fopen(path.c_str(), "wb");
    if (!file || std::fwrite(contents.data(), 1, contents.size(), file) !=
                     contents.size()) {
        std::perror(path.c_str());
        std::exit(2);
    }
    std::fclose(file);
    return path;
}

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

void expect_refused(const Bytes &contents, const char *name,
                    std::size_t inputs, const char *reason)
{
    const std::string path = write(contents, name);
    try {
        libreecho::WakeClassifier classifier(path, inputs);
        std::fprintf(stderr, "FAIL: %s was accepted\n", name);
        ++failures;
    } catch (const std::runtime_error &error) {
        if (!std::strstr(error.what(), reason)) {
            std::fprintf(stderr, "FAIL: %s refused for '%s', expected '%s'\n",
                         name, error.what(), reason);
            ++failures;
        }
    }
    std::remove(path.c_str());
}

/* A 2x3x2 input -> Flatten -> Gemm(6->4, weight [6,4]) -> Relu
 * -> Gemm(4->1, transB, weight [1,4], alpha/beta) -> Sigmoid. */
const std::vector<float> kW1 = {
    0.5f, -1.0f, 0.25f, 0.0f,  -0.5f, 0.75f, 1.0f, 0.1f,
    0.2f, 0.3f, -0.4f, 0.6f,   0.9f, -0.2f, 0.05f, -0.7f,
    -0.3f, 0.4f, 0.8f, -0.9f,  0.6f, 0.0f, -0.1f, 0.35f,
};
const std::vector<float> kB1 = {0.1f, -0.2f, 0.05f, 0.3f};
const std::vector<float> kW2 = {1.5f, -0.75f, 0.5f, 2.0f};
const float kB2 = -0.25f;
const float kAlpha = 0.8f;
const float kBeta = 1.5f;

Bytes reference_graph(const Bytes &extra_node = Bytes(),
                      const std::string &first_op = "Flatten")
{
    Bytes graph;
    graph += node(first_op, {"x"}, "flat", attribute_int("axis", 1));
    graph += node("Gemm", {"flat", "w1", "b1"}, "h");
    graph += node("Relu", {"h"}, "r");
    graph += node("Gemm", {"r", "w2", "b2"}, "logit",
                  attribute_int("transB", 1) + attribute_float("alpha", kAlpha) +
                      attribute_float("beta", kBeta));
    graph += node("Sigmoid", {"logit"}, "y");
    graph += extra_node;
    graph += bytes_field(2, "test");
    graph += bytes_field(5, tensor("w1", {6, 4}, kW1));
    graph += bytes_field(5, tensor("b1", {4}, kB1));
    graph += bytes_field(5, tensor("w2", {1, 4}, kW2));
    graph += bytes_field(5, tensor("b2", {1}, {kB2}));
    graph += bytes_field(5, tensor("shape", {2}, {}, 7));
    graph += value_info(11, "x");
    graph += value_info(12, "y");
    return graph;
}

float direct(const float *x)
{
    float hidden[4];
    float logit = 0.0f;

    for (int o = 0; o < 4; ++o) {
        float sum = kB1[o];
        for (int i = 0; i < 6; ++i)
            sum += x[i] * kW1[i * 4 + o];
        hidden[o] = sum > 0.0f ? sum : 0.0f;
    }
    for (int i = 0; i < 4; ++i)
        logit += hidden[i] * kW2[i];
    logit = kAlpha * logit + kBeta * kB2;
    return 1.0f / (1.0f + std::exp(-logit));
}

}  // namespace

int main()
{
    const std::string path = write(model(reference_graph()), "valid");
    {
        libreecho::WakeClassifier classifier(path, 6);
        const float inputs[3][6] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f},
            {1.0f, -2.0f, 0.5f, 3.0f, -1.0f, 0.25f},
            {-0.5f, 0.75f, 2.0f, -3.0f, 1.5f, 0.0f},
        };
        for (const auto &input : inputs) {
            const float got = classifier.Run(input);
            const float want = direct(input);
            if (std::fabs(got - want) > 1e-6f) {
                std::fprintf(stderr, "FAIL: score %.7f, expected %.7f\n",
                             got, want);
                ++failures;
            }
        }
        /* Run twice: no state may carry between calls. */
        expect(classifier.Run(inputs[1]) == classifier.Run(inputs[1]),
               "classifier is stateless");
    }
    std::remove(path.c_str());

    expect_refused(model(reference_graph()), "wrong-width", 7,
                   "layer sizes do not chain");
    expect_refused(model(reference_graph(Bytes(), "Softmax")), "operator", 6,
                   "unsupported operator Softmax");
    expect_refused(model(reference_graph(node("Relu", {"y"}, "z"))),
                   "dangling", 6, "single score");
    expect_refused(Bytes("\x0a\xff", 2), "garbage", 6, "not a valid ONNX");
    expect_refused(Bytes(), "empty", 6, "size is out of range");
    {
        Bytes graph = reference_graph();
        graph += bytes_field(5, tensor("extra", {3}, {1.0f, 2.0f}));
        expect_refused(model(graph), "short-tensor", 6,
                       "size does not match shape");
    }
    {
        /* A Gemm whose weight is not float32 must be refused. */
        Bytes graph;
        graph += node("Flatten", {"x"}, "flat", attribute_int("axis", 1));
        graph += node("Gemm", {"flat", "shape"}, "y");
        graph += bytes_field(5, tensor("shape", {6, 1}, {}, 7));
        graph += value_info(11, "x");
        graph += value_info(12, "y");
        expect_refused(model(graph), "int-weight", 6, "not float32");
    }
    {
        Bytes graph = node("Gemm", {"x", "shared"}, "h");
        graph += node("Gemm", {"h", "shared"}, "r");
        graph += node("Gemm", {"r", "score"}, "y");
        graph += bytes_field(5, tensor("shared", {1024, 1024},
                                       std::vector<float>(1024 * 1024)));
        graph += bytes_field(5, tensor("score", {1024, 1}, std::vector<float>(1024)));
        graph += value_info(11, "x");
        graph += value_info(12, "y");
        expect_refused(model(graph), "parameter-budget", 1024, "parameter budget");
    }
    expect_refused(model(Bytes()), "no-nodes", 6, "one input and one output");

    if (failures) {
        std::fprintf(stderr, "%d wake classifier checks failed\n", failures);
        return 1;
    }
    std::printf("wake classifier tests passed\n");
    return 0;
}
