// SPDX-License-Identifier: Apache-2.0
#include <ooa/joc_decoder.hpp>

#include <algorithm>
#include <cmath>
#include <utility>

namespace ooa {
namespace {

constexpr std::array<unsigned, 5> channels_for_config{5, 7, 7, 5, 7};
constexpr std::array<unsigned, 8> bands_for_code{1, 3, 5, 7, 9, 12, 15, 23};
constexpr std::array<unsigned, 6> alphabet_sizes{96, 192, 96, 192, 5, 7};

bool valid_tree(JocHuffmanTree tree, unsigned symbols) {
    if (tree.size() != symbols - 1) return false;
    // Every internal node is reached once from root 0; leaves cover the alphabet.
    std::vector<bool> nodes(tree.size()), leaves(symbols);
    std::vector<int> pending{0};
    while (!pending.empty()) {
        const int index = pending.back();
        pending.pop_back();
        if (nodes[index]) return false;
        nodes[index] = true;
        for (int child : tree[index]) {
            if (child >= 0) {
                if (!child || static_cast<std::size_t>(child) >= tree.size()) return false;
                pending.push_back(child);
            } else {
                if (child < -static_cast<int>(symbols)) return false;
                const int symbol = -child - 1;
                if (leaves[symbol]) return false;
                leaves[symbol] = true;
            }
        }
    }
    return std::ranges::find(leaves, false) == leaves.end();
}

struct SyntaxError {
    JocDecodeError code;
    std::size_t bit;
};

class PayloadSyntax {
public:
    explicit PayloadSyntax(BitReader reader) : bits_(reader) {}

    unsigned read(unsigned width) {
        std::uint64_t value{};
        if (!bits_.read(width, value))
            throw SyntaxError{JocDecodeError::truncated, bits_.position() + bits_.remaining_bits()};
        return static_cast<unsigned>(value);
    }

    unsigned bounded(unsigned width, unsigned limit, JocDecodeError error) {
        const auto start = bits_.position();
        const auto value = read(width);
        if (value >= limit) throw SyntaxError{error, start};
        return value;
    }

    unsigned symbol(JocHuffmanTree tree) {
        int node = 0;
        do {
            node = tree[node][read(1)];
        } while (node > 0);
        return static_cast<unsigned>(-node - 1);
    }

    unsigned finish(std::size_t start) {
        const unsigned padding = (8 - (bits_.position() - start) % 8) % 8;
        read(padding);
        if (bits_.remaining_bits())
            throw SyntaxError{JocDecodeError::invalid_padding, bits_.position()};
        return padding;
    }

private:
    BitReader bits_;
};

void read_info(PayloadSyntax& syntax, JocDecodedObject& row) {
    row.side_info_present = syntax.read(1);
    if (!row.side_info_present) return;
    row.band_count = bands_for_code[syntax.read(3)];
    row.sparse = syntax.read(1);
    row.quantization_steps = syntax.read(1) ? 192 : 96;
    row.slope = syntax.read(1) ? JocSlope::steep : JocSlope::smooth;
    row.data_points = syntax.read(1) + 1;
    if (row.slope == JocSlope::steep) {
        for (std::size_t dp = 0; dp < row.data_points; ++dp)
            row.offsets[dp] = syntax.read(5) + 1;
    }
}

void read_dense(PayloadSyntax& syntax, JocHuffmanTree codes, JocDecodedObject& row,
                unsigned channels) {
    for (std::size_t dp = 0; dp < row.data_points; ++dp) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            unsigned q = row.quantization_steps / 2;
            for (std::size_t pb = 0; pb < row.band_count; ++pb) {
                q = (q + syntax.symbol(codes)) % row.quantization_steps;
                row.coefficients.push_back(static_cast<std::uint8_t>(q));
            }
        }
    }
}

void read_sparse(PayloadSyntax& syntax, JocHuffmanTree positions, JocHuffmanTree values,
                 JocDecodedObject& row, unsigned channels) {
    const unsigned offset = row.quantization_steps == 96 ? 50 : 100;
    const auto plane = channels * row.band_count;
    row.coefficients.assign(plane * row.data_points, static_cast<std::uint8_t>(offset));
    for (std::size_t dp = 0; dp < row.data_points; ++dp) {
        std::array<unsigned, 23> selected{};
        unsigned previous_code = syntax.bounded(3, channels, JocDecodeError::invalid_channel_index);
        selected[0] = previous_code;
        // §6.6.2 Pseudocode 2 adds adjacent transmitted channel symbols.
        for (std::size_t pb = 1; pb < row.band_count; ++pb) {
            const unsigned code = syntax.symbol(positions);
            selected[pb] = (previous_code + code) % channels;
            previous_code = code;
        }
        for (std::size_t pb = 0; pb < row.band_count; ++pb) {
            const auto index = dp * plane + selected[pb] * row.band_count + pb;
            const unsigned previous = pb ? row.coefficients[index - 1] : offset;
            row.coefficients[index] = (previous + syntax.symbol(values)) % row.quantization_steps;
        }
    }
}

} // namespace

std::optional<JocObjectMatrix> JocDecodedObject::matrix() const noexcept {
    if (!side_info_present) return std::nullopt;
    return JocObjectMatrix{band_count, quantization_steps, data_points, slope, offsets, coefficients};
}

std::optional<JocDecoder> JocDecoder::create(JocCodebooks books) {
    const std::array trees{books.coarse_matrix, books.fine_matrix, books.coarse_vector,
                           books.fine_vector, books.five_channels, books.seven_channels};
    JocDecoder decoder;
    for (std::size_t i = 0; i < trees.size(); ++i) {
        if (!valid_tree(trees[i], alphabet_sizes[i])) return std::nullopt;
        decoder.trees_[i].assign(trees[i].begin(), trees[i].end());
    }
    return decoder;
}

JocDecodeResult JocDecoder::decode(BitRange payload) {
    auto reader = BitReader::from_range(payload);
    if (!reader) return {JocDecodeError::invalid_range, 0, payload.start_bit, {}};
    PayloadSyntax syntax(*reader);
    JocDecodedFrame frame;
    try {
        frame.downmix_config = syntax.bounded(3, channels_for_config.size(),
                                               JocDecodeError::reserved_downmix);
        frame.channels = channels_for_config[frame.downmix_config];
        const auto count = syntax.bounded(6, 16, JocDecodeError::invalid_object_count) + 1;
        syntax.bounded(3, 1, JocDecodeError::unsupported_extension);
        frame.clip_gain_x = syntax.read(3);
        frame.clip_gain_y = syntax.read(5);
        frame.clip_gain = 1.0 + std::ldexp(frame.clip_gain_y / 32.0,
                                          static_cast<int>(frame.clip_gain_x) - 4);
        frame.sequence_count = syntax.read(10);
        frame.reset_history = !last_sequence_ || frame.sequence_count == 0 ||
            frame.sequence_count != *last_sequence_ % 1023 + 1 ||
            last_downmix_ != frame.downmix_config || count != last_object_count_;
        frame.objects.resize(count);
        for (auto& row : frame.objects) read_info(syntax, row);

        for (auto& row : frame.objects) {
            if (!row.side_info_present) continue;
            const unsigned fine = row.quantization_steps == 192;
            if (row.sparse) {
                read_sparse(syntax, trees_[frame.channels == 5 ? 4 : 5], trees_[2 + fine],
                            row, frame.channels);
            } else {
                row.coefficients.reserve(row.data_points * frame.channels * row.band_count);
                read_dense(syntax, trees_[fine], row, frame.channels);
            }
        }
        frame.padding_bits = syntax.finish(payload.start_bit);
    } catch (const SyntaxError& error) {
        return {error.code, 0, error.bit, {}};
    }

    last_object_count_ = static_cast<unsigned>(frame.objects.size());
    last_sequence_ = frame.sequence_count;
    last_downmix_ = frame.downmix_config;
    return {JocDecodeError::none, payload.bit_count, 0, std::move(frame)};
}

void JocDecoder::reset() noexcept {
    last_sequence_.reset();
}

} // namespace ooa
