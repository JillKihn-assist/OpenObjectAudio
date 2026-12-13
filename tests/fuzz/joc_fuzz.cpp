// SPDX-License-Identifier: Apache-2.0
// JOC payloads (ETSI TS 103 420 §6) through one decoder and one reconstructor,
// as one programme's consecutive frames: each record is a payload bit range,
// and bit 6 of its first byte resets both before it, as a seek does. Decoded
// matrices are applied to one frame of QMF slots.
//
// The Huffman codebooks are TS 103 420 Annex A when the build has the extracted
// tables (OOA_ETSI_TABLES_DIR), so payloads from real streams decode as they do
// in the library; otherwise complete balanced trees over the same alphabets.
#include "fuzz_support.hpp"

#include <ooa/joc_decoder.hpp>

#ifdef OOA_FUZZ_ETSI_HEADER
#include OOA_FUZZ_ETSI_HEADER
#endif

#include <array>
#include <cmath>
#include <optional>
#include <vector>

namespace {
using namespace ooa;

#ifndef OOA_FUZZ_ETSI_HEADER
using Tree = std::vector<JocHuffmanNode>;

int balanced(Tree& tree, unsigned low, unsigned high) {
    if (high == low + 1)
        return -static_cast<int>(low) - 1;
    const auto index = tree.size();
    tree.emplace_back();
    const auto mid = (low + high) / 2;
    const int left = balanced(tree, low, mid);
    const int right = balanced(tree, mid, high);
    tree[index] = {left, right};
    return static_cast<int>(index);
}

const std::array<Tree, 6>& balanced_trees() {
    static const auto trees = [] {
        constexpr std::array<unsigned, 6> alphabet{96, 192, 96, 192, 5, 7};
        std::array<Tree, 6> t;
        for (unsigned i = 0; i < t.size(); ++i)
            balanced(t[i], 0, alphabet[i]);
        return t;
    }();
    return trees;
}
#endif

JocCodebooks codebooks() {
#ifdef OOA_FUZZ_ETSI_HEADER
    using namespace ooa::etsi_ts103420;
    return {joc_huff_code_coarse_generic, joc_huff_code_fine_generic, joc_huff_code_coarse_coeff_sparse,
            joc_huff_code_fine_coeff_sparse, joc_huff_code_5ch_pos_index_sparse,
            joc_huff_code_7ch_pos_index_sparse};
#else
    const auto& t = balanced_trees();
    return {t[0], t[1], t[2], t[3], t[4], t[5]};
#endif
}

void check_matrix(const JocObjectMatrix& m, unsigned channels) {
    OOA_FUZZ_CHECK(m.quantization_steps == 96 || m.quantization_steps == 192);
    OOA_FUZZ_CHECK(m.data_points == 1 || m.data_points == 2);
    OOA_FUZZ_CHECK(m.band_count >= 1 && m.band_count <= 64);
    OOA_FUZZ_CHECK(m.coefficients.size() == m.data_points * channels * m.band_count);
    for (const auto value : m.coefficients)
        OOA_FUZZ_CHECK(value < m.quantization_steps);
    if (m.slope == JocSlope::steep)
        for (std::size_t p = 0; p < m.data_points; ++p)
            OOA_FUZZ_CHECK(m.offsets[p] >= 1 && m.offsets[p] <= 32);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    auto decoder = JocDecoder::create(codebooks());
    OOA_FUZZ_CHECK(decoder.has_value());
    JocReconstructor reconstructor;
    std::vector<JocQmfSlot> input, output;

    ooa::fuzz::Records records({data, size});
    std::span<const std::uint8_t> record;
    for (unsigned frame_index = 0; records.next(record); ++frame_index) {
        if (!record.empty() && (record[0] & 0x40)) {
            decoder->reset();
            reconstructor.reset();
        }
        const auto range = ooa::fuzz::bit_range(record);
        const auto result = decoder->decode(range);
        if (result.error != JocDecodeError::none) {
            OOA_FUZZ_CHECK(result.consumed_bits == 0);
            OOA_FUZZ_CHECK(result.error_bit <= range.bytes.size() * 8);
            reconstructor.reset();
            continue;
        }
        OOA_FUZZ_CHECK(result.consumed_bits == range.bit_count);
        const auto& frame = result.frame;
        OOA_FUZZ_CHECK(frame.channels == 5 || frame.channels == 7);
        OOA_FUZZ_CHECK(!frame.objects.empty() && frame.objects.size() <= 16);
        OOA_FUZZ_CHECK(std::isfinite(frame.clip_gain));

        std::vector<JocObjectMatrix> rows;
        for (const auto& object : frame.objects) {
            const auto matrix = object.matrix();
            OOA_FUZZ_CHECK(matrix.has_value() == object.side_info_present);
            if (!matrix)
                continue;
            check_matrix(*matrix, frame.channels);
            rows.push_back(*matrix);
        }
        if (frame.reset_history)
            reconstructor.reset();
        if (rows.empty() || reconstructor.begin_frame(frame.channels, rows, frame.clip_gain) !=
                                JocReconstructionStatus::ok) {
            reconstructor.reset();
            continue;
        }
        constexpr std::size_t slots = JocReconstructor::frame_slots;
        input.assign(slots * frame.channels, {});
        for (std::size_t i = 0; i < input.size(); ++i)
            for (std::size_t band = 0; band < 64; ++band)
                input[i][band] = {static_cast<double>((i + band + frame_index) % 7) - 3.0,
                                  static_cast<double>(band % 3)};
        output.assign(slots * rows.size(), {});
        OOA_FUZZ_CHECK(reconstructor.process(input, output) == JocReconstructionStatus::ok);
        for (const auto& slot : output)
            for (const auto& value : slot)
                OOA_FUZZ_CHECK(std::isfinite(value.real()) && std::isfinite(value.imag()));
    }
    return 0;
}
