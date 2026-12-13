#include "wake_classifier.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>

namespace libreecho {
namespace {

/* Owner models are capped at 8 MiB by src/wake_model.h; allow the same. */
constexpr std::size_t kMaxFileBytes = 8U * 1024U * 1024U;

struct Field {
    unsigned int number = 0;
    unsigned int wire = 0;
    std::uint64_t value = 0;
    const unsigned char *data = nullptr;
    std::size_t size = 0;
};

class Reader {
public:
    Reader(const unsigned char *data, std::size_t size)
        : at_(data), end_(data + size) {}

    bool Next(Field *field)
    {
        std::uint64_t key;

        if (at_ == end_)
            return false;
        key = Varint();
        field->number = static_cast<unsigned int>(key >> 3);
        field->wire = static_cast<unsigned int>(key & 7U);
        field->data = nullptr;
        field->size = 0;
        field->value = 0;
        switch (field->wire) {
        case 0:
            field->value = Varint();
            break;
        case 1:
            Take(8, field);
            break;
        case 2:
            Take(static_cast<std::size_t>(Varint()), field);
            break;
        case 5:
            Take(4, field);
            break;
        default:
            throw std::runtime_error("classifier is not a valid ONNX file");
        }
        return true;
    }

private:
    std::uint64_t Varint()
    {
        std::uint64_t value = 0;

        for (unsigned int shift = 0; shift < 64; shift += 7) {
            if (at_ == end_)
                break;
            const unsigned char byte = *at_++;
            value |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
            if (!(byte & 0x80U))
                return value;
        }
        throw std::runtime_error("classifier is not a valid ONNX file");
    }

    void Take(std::size_t size, Field *field)
    {
        if (size > static_cast<std::size_t>(end_ - at_))
            throw std::runtime_error("classifier is not a valid ONNX file");
        field->data = at_;
        field->size = size;
        at_ += size;
    }

    const unsigned char *at_;
    const unsigned char *end_;
};

std::string text(const Field &field)
{
    return std::string(reinterpret_cast<const char *>(field.data), field.size);
}

float as_float(const unsigned char *bytes)
{
    float value;
    std::uint32_t bits = static_cast<std::uint32_t>(bytes[0]) |
                         static_cast<std::uint32_t>(bytes[1]) << 8 |
                         static_cast<std::uint32_t>(bytes[2]) << 16 |
                         static_cast<std::uint32_t>(bytes[3]) << 24;

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

struct Tensor {
    std::vector<std::int64_t> dims;
    std::vector<float> values;
    bool is_float = false;
};

struct Node {
    std::string op;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::int64_t axis = 1;
    std::int64_t trans_a = 0;
    std::int64_t trans_b = 0;
    float alpha = 1.0f;
    float beta = 1.0f;
};

Tensor parse_tensor(const unsigned char *data, std::size_t size,
                    std::string *name)
{
    Reader reader(data, size);
    Field field;
    Tensor tensor;
    std::int64_t data_type = 0;

    while (reader.Next(&field)) {
        if (field.number == 1 && field.wire == 0) {
            tensor.dims.push_back(static_cast<std::int64_t>(field.value));
        } else if (field.number == 1 && field.wire == 2) {
            /* Packed repeated int64: the payload is a run of varints. */
            const unsigned char *at = field.data;
            const unsigned char *end = field.data + field.size;
            while (at < end) {
                std::uint64_t value = 0;
                unsigned int shift = 0;
                for (;;) {
                    if (at == end || shift >= 64)
                        throw std::runtime_error("classifier tensor is malformed");
                    const unsigned char byte = *at++;
                    value |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
                    shift += 7;
                    if (!(byte & 0x80U))
                        break;
                }
                tensor.dims.push_back(static_cast<std::int64_t>(value));
            }
        } else if (field.number == 2 && field.wire == 0) {
            data_type = static_cast<std::int64_t>(field.value);
        } else if (field.number == 4 && field.wire == 2) {
            if (field.size % 4 != 0)
                throw std::runtime_error("classifier tensor is malformed");
            for (std::size_t i = 0; i < field.size; i += 4)
                tensor.values.push_back(as_float(field.data + i));
        } else if (field.number == 4 && field.wire == 5) {
            tensor.values.push_back(as_float(field.data));
        } else if (field.number == 8 && field.wire == 2) {
            *name = text(field);
        } else if (field.number == 9 && field.wire == 2) {
            if (field.size % 4 != 0)
                throw std::runtime_error("classifier tensor is malformed");
            tensor.values.resize(field.size / 4);
            for (std::size_t i = 0; i < tensor.values.size(); ++i)
                tensor.values[i] = as_float(field.data + i * 4);
        } else if (field.number == 13 ||
                   (field.number == 14 && field.wire == 0 && field.value != 0)) {
            throw std::runtime_error(
                "classifier uses external tensor data");
        }
    }
    /* Non-float initializers (shape constants) are only an error if a Gemm
     * uses them; the operator check reports the real problem first. */
    if (data_type != 1) {
        tensor.values.clear();
        return tensor;
    }
    tensor.is_float = true;
    std::size_t expected = 1;
    for (std::int64_t dim : tensor.dims) {
        if (dim <= 0 || dim > (1 << 20))
            throw std::runtime_error("classifier tensor shape is invalid");
        if (expected > (kMaxFileBytes / sizeof(float)) / static_cast<std::size_t>(dim))
            throw std::runtime_error("classifier tensor exceeds parameter budget");
        expected *= static_cast<std::size_t>(dim);
    }
    if (tensor.values.size() != expected)
        throw std::runtime_error("classifier tensor size does not match shape");
    return tensor;
}

Node parse_node(const unsigned char *data, std::size_t size)
{
    Reader reader(data, size);
    Field field;
    Node node;

    while (reader.Next(&field)) {
        if (field.number == 1 && field.wire == 2) {
            node.inputs.push_back(text(field));
        } else if (field.number == 2 && field.wire == 2) {
            node.outputs.push_back(text(field));
        } else if (field.number == 4 && field.wire == 2) {
            node.op = text(field);
        } else if (field.number == 5 && field.wire == 2) {
            Reader attribute(field.data, field.size);
            Field part;
            std::string name;
            float f = 0.0f;
            std::int64_t i = 0;

            while (attribute.Next(&part)) {
                if (part.number == 1 && part.wire == 2)
                    name = text(part);
                else if (part.number == 2 && part.wire == 5)
                    f = as_float(part.data);
                else if (part.number == 3 && part.wire == 0)
                    i = static_cast<std::int64_t>(part.value);
            }
            if (name == "axis")
                node.axis = i;
            else if (name == "transA")
                node.trans_a = i;
            else if (name == "transB")
                node.trans_b = i;
            else if (name == "alpha")
                node.alpha = f;
            else if (name == "beta")
                node.beta = f;
        } else if (field.number == 7 && field.wire == 2) {
            const std::string domain = text(field);
            if (!domain.empty() && domain != "ai.onnx")
                throw std::runtime_error(
                    "classifier uses a custom operator domain");
        }
    }
    return node;
}

std::string value_info_name(const Field &field)
{
    Reader reader(field.data, field.size);
    Field part;

    while (reader.Next(&part))
        if (part.number == 1 && part.wire == 2)
            return text(part);
    return std::string();
}

}  // namespace

WakeClassifier::WakeClassifier(const std::string &path,
                               std::size_t input_elements)
{
    std::ifstream file(path, std::ios::binary);
    std::vector<unsigned char> bytes;
    std::vector<Node> nodes;
    std::map<std::string, Tensor> initializers;
    std::vector<std::string> graph_inputs;
    std::vector<std::string> graph_outputs;

    if (!file)
        throw std::runtime_error("unable to open " + path);
    bytes.assign(std::istreambuf_iterator<char>(file),
                 std::istreambuf_iterator<char>());
    if (bytes.empty() || bytes.size() > kMaxFileBytes)
        throw std::runtime_error("classifier file size is out of range");

    {
        Reader model(bytes.data(), bytes.size());
        Field field;
        bool have_graph = false;

        while (model.Next(&field)) {
            if (field.number != 7 || field.wire != 2)
                continue;
            if (have_graph)
                throw std::runtime_error("classifier has two graphs");
            have_graph = true;
            Reader graph(field.data, field.size);
            Field part;
            while (graph.Next(&part)) {
                if (part.wire != 2)
                    continue;
                if (part.number == 1) {
                    nodes.push_back(parse_node(part.data, part.size));
                } else if (part.number == 5) {
                    std::string name;
                    Tensor tensor = parse_tensor(part.data, part.size, &name);
                    initializers[name] = std::move(tensor);
                } else if (part.number == 11) {
                    graph_inputs.push_back(value_info_name(part));
                } else if (part.number == 12) {
                    graph_outputs.push_back(value_info_name(part));
                }
            }
        }
        if (!have_graph)
            throw std::runtime_error("classifier has no graph");
    }

    std::string input;
    for (const std::string &name : graph_inputs)
        if (!initializers.count(name)) {
            if (!input.empty())
                throw std::runtime_error("classifier has more than one input");
            input = name;
        }
    if (input.empty() || graph_outputs.size() != 1)
        throw std::runtime_error("classifier must have one input and one output");

    /* The graph is a chain: every node consumes the previous value. */
    std::string current = input;
    std::size_t width = input_elements;
    // Count each materialized copy, including broadcast biases.
    std::size_t remaining = kMaxFileBytes / sizeof(float);
    for (const Node &node : nodes) {
        if (node.outputs.size() != 1 || node.inputs.empty() ||
            node.inputs[0] != current)
            throw std::runtime_error("classifier graph is not a simple chain");
        if (node.op == "Flatten") {
            if (node.inputs.size() != 1 || node.axis != 1)
                throw std::runtime_error("classifier Flatten must use axis 1");
        } else if (node.op == "Relu" || node.op == "Sigmoid") {
            Layer layer;
            layer.kind = node.op == "Relu" ? Layer::kRelu : Layer::kSigmoid;
            layer.inputs = layer.outputs = width;
            layers_.push_back(std::move(layer));
        } else if (node.op == "Gemm") {
            if (node.inputs.size() < 2 || node.inputs.size() > 3 ||
                node.trans_a != 0)
                throw std::runtime_error("classifier Gemm form is unsupported");
            auto weight = initializers.find(node.inputs[1]);
            if (weight == initializers.end() || weight->second.dims.size() != 2 ||
                !weight->second.is_float)
                throw std::runtime_error(
                    "classifier Gemm weight is missing or not float32");
            const std::size_t rows =
                static_cast<std::size_t>(weight->second.dims[0]);
            const std::size_t cols =
                static_cast<std::size_t>(weight->second.dims[1]);
            Layer layer;
            layer.kind = Layer::kGemm;
            layer.inputs = node.trans_b ? cols : rows;
            layer.outputs = node.trans_b ? rows : cols;
            layer.alpha = node.alpha;
            layer.beta = node.beta;
            if (layer.inputs != width)
                throw std::runtime_error("classifier layer sizes do not chain");
            const auto weights = weight->second.values.size();
            const auto biases = node.inputs.size() == 3 ? layer.outputs : 0U;
            if (weights > remaining || biases > remaining - weights)
                throw std::runtime_error("classifier exceeds parameter budget");
            remaining -= weights + biases;
            /* Store as outputs x inputs so Run reads rows contiguously. */
            layer.weight.resize(layer.outputs * layer.inputs);
            for (std::size_t o = 0; o < layer.outputs; ++o)
                for (std::size_t i = 0; i < layer.inputs; ++i)
                    layer.weight[o * layer.inputs + i] = node.trans_b
                        ? weight->second.values[o * cols + i]
                        : weight->second.values[i * cols + o];
            if (node.inputs.size() == 3 && !node.inputs[2].empty()) {
                auto bias = initializers.find(node.inputs[2]);
                if (bias == initializers.end() || !bias->second.is_float)
                    throw std::runtime_error(
                        "classifier Gemm bias is missing or not float32");
                if (bias->second.values.size() == layer.outputs) {
                    layer.bias = bias->second.values;
                } else if (bias->second.values.size() == 1) {
                    layer.bias.assign(layer.outputs, bias->second.values[0]);
                } else {
                    throw std::runtime_error("classifier Gemm bias size is invalid");
                }
            }
            width = layer.outputs;
            layers_.push_back(std::move(layer));
        } else {
            throw std::runtime_error("classifier uses unsupported operator " +
                                     node.op);
        }
        current = node.outputs[0];
    }
    if (current != graph_outputs[0] || width != 1 || layers_.empty())
        throw std::runtime_error("classifier must end in a single score");
    a_.resize(input_elements);
    b_.resize(input_elements);
    for (const Layer &layer : layers_)
        if (layer.outputs > a_.size()) {
            a_.resize(layer.outputs);
            b_.resize(layer.outputs);
        }
}

float WakeClassifier::Run(const float *input)
{
    std::memcpy(a_.data(), input, layers_.front().inputs * sizeof(float));
    for (const Layer &layer : layers_) {
        switch (layer.kind) {
        case Layer::kGemm:
            for (std::size_t o = 0; o < layer.outputs; ++o) {
                const float *row = layer.weight.data() + o * layer.inputs;
                float sum = 0.0f;
                for (std::size_t i = 0; i < layer.inputs; ++i)
                    sum += row[i] * a_[i];
                b_[o] = layer.alpha * sum +
                        (layer.bias.empty() ? 0.0f : layer.beta * layer.bias[o]);
            }
            a_.swap(b_);
            break;
        case Layer::kRelu:
            for (std::size_t i = 0; i < layer.outputs; ++i)
                a_[i] = a_[i] > 0.0f ? a_[i] : 0.0f;
            break;
        case Layer::kSigmoid:
            for (std::size_t i = 0; i < layer.outputs; ++i)
                a_[i] = 1.0f / (1.0f + std::exp(-a_[i]));
            break;
        }
    }
    return a_[0];
}

}  // namespace libreecho
