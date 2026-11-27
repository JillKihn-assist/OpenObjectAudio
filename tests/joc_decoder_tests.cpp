// SPDX-License-Identifier: Apache-2.0
#include <ooa/joc_decoder.hpp>

#ifdef OOA_TEST_ETSI_HEADER
#include OOA_TEST_ETSI_HEADER
#endif

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Tree = std::vector<JocHuffmanNode>;
using Trees = std::array<Tree, 6>;
constexpr std::array<unsigned, 6> alphabet{96, 192, 96, 192, 5, 7};

void check(bool value, const char* expr, int line) {
    if (!value)
        throw std::runtime_error(std::to_string(line) + " " + expr);
}
#define CHECK(x) check(static_cast<bool>(x), #x, __LINE__)

struct Writer {
    std::vector<std::uint8_t> bytes;
    std::size_t count{};
    std::size_t start{};

    explicit Writer(unsigned prefix = 0) : start(prefix) { put(0xff, prefix); }
    void put(unsigned value, unsigned width) {
        while (width--) {
            if (!(count % 8))
                bytes.push_back(0);
            bytes.back() |= ((value >> width) & 1) << (7 - count % 8);
            ++count;
        }
    }
    void header(unsigned seq, unsigned config = 0, unsigned objects = 1, unsigned ext = 0,
                unsigned x = 4, unsigned y = 0) {
        put(config, 3);
        put(objects - 1, 6);
        put(ext, 3);
        put(x, 3);
        put(y, 5);
        put(seq, 10);
    }
    void info(unsigned band_code, bool sparse, bool fine, bool steep = false, unsigned points = 1,
              std::array<unsigned, 2> offsets = {}) {
        put(1, 1);
        put(band_code, 3);
        put(sparse, 1);
        put(fine, 1);
        put(steep, 1);
        put(points - 1, 1);
        if (steep)
            for (unsigned i = 0; i < points; ++i)
                put(offsets[i] - 1, 5);
    }
    void finish() { put(0xff, (8 - (count - start) % 8) % 8); }
    BitRange range() const { return {bytes, start, count - start}; }
};

int make_tree(Tree& tree, unsigned low, unsigned high) {
    if (high == low + 1)
        return -static_cast<int>(low) - 1;
    const auto idx = tree.size();
    tree.emplace_back();
    const auto mid = (low + high) / 2;
    const int left = make_tree(tree, low, mid);
    const int right = make_tree(tree, mid, high);
    tree[idx] = {left, right};
    return static_cast<int>(idx);
}

JocCodebooks views(const Trees& t) { return {t[0], t[1], t[2], t[3], t[4], t[5]}; }

struct Codewords {
    std::array<std::vector<std::string>, 6> by_symbol;
    explicit Codewords(const JocCodebooks& b) {
        const std::array ts{b.coarse_matrix, b.fine_matrix,   b.coarse_vector,
                            b.fine_vector,   b.five_channels, b.seven_channels};
        for (unsigned i = 0; i < ts.size(); ++i) {
            by_symbol[i].resize(alphabet[i]);
            visit(ts[i], 0, "", by_symbol[i]);
        }
    }
    static void visit(JocHuffmanTree tree, int node, std::string path,
                      std::vector<std::string>& words) {
        if (node < 0) {
            words.at(-node - 1) = std::move(path);
        } else {
            visit(tree, tree[node][0], path + '0', words);
            visit(tree, tree[node][1], path + '1', words);
        }
    }
    void write(Writer& w, unsigned tree, unsigned value) const {
        for (char b : by_symbol.at(tree).at(value))
            w.put(b == '1', 1);
    }
};

JocDecodedFrame decode(JocDecoder& d, Writer& w) {
    w.finish();
    auto result = d.decode(w.range());
    CHECK(result.error == JocDecodeError::none);
    CHECK(result.consumed_bits == w.count - w.start);
    return std::move(result.frame);
}

void leaf_sweep(JocDecoder& decoder, const Codewords& cw) {
    for (unsigned fine : {0u, 1u}) {
        const auto quant = fine ? 192u : 96u;
        const auto dense_base = quant / 2, sparse_base = fine ? 100u : 50u;
        for (unsigned delta = 0; delta < quant; ++delta) {
            Writer w(5);
            w.header(0, 0, 2);
            w.info(0, false, fine);
            w.info(0, true, fine);
            for (int ch = 0; ch < 5; ++ch)
                cw.write(w, fine, ch == 2 ? delta : 0);
            w.put(4, 3);
            cw.write(w, 2 + fine, delta);
            auto f = decode(decoder, w);
            for (unsigned ch = 0; ch < 5; ++ch) {
                CHECK(f.objects[0].coefficients[ch] ==
                      (ch == 2 ? (dense_base + delta) % quant : dense_base));
                CHECK(f.objects[1].coefficients[ch] ==
                      (ch == 4 ? (sparse_base + delta) % quant : sparse_base));
            }
        }
    }
    for (unsigned channels : {5u, 7u}) {
        for (unsigned delta = 0; delta < channels; ++delta) {
            Writer w;
            w.header(0, channels == 5 ? 0 : 1);
            w.info(1, true, false);
            w.put(1, 3);
            cw.write(w, channels == 5 ? 4 : 5, delta);
            cw.write(w, channels == 5 ? 4 : 5, 2);
            for (unsigned value : {3u, 3u, 3u})
                cw.write(w, 2, value);
            auto q = decode(decoder, w).objects[0].coefficients;
            std::array<unsigned, 3> selected{1, (1 + delta) % channels, (delta + 2) % channels};
            for (unsigned ch = 0; ch < channels; ++ch) {
                unsigned previous = 50;
                for (unsigned b = 0; b < 3; ++b) {
                    previous = ch == selected[b] ? previous + 3 : 50;
                    CHECK(q[ch * 3 + b] == previous);
                }
            }
        }
    }
}

void sparse_example(JocDecoder& d, const Codewords& cw) {
    // Raw position symbols [4,3,1,0,0] select [4,2,4,1,0] in Pseudocode 2.
    Writer w;
    w.header(0);
    w.info(2, true, false, true, 2, {1, 32});
    for (unsigned point = 0; point < 2; ++point) {
        w.put(4, 3);
        for (unsigned pos : {3, 1, 0, 0})
            cw.write(w, 4, pos);
        for (unsigned v : {95, 48, 47, 0, 1})
            cw.write(w, 2, v);
    }
    const auto row = decode(d, w).objects[0];
    const std::vector<std::uint8_t> expected{50, 50, 50, 50, 51, 50, 50, 50, 50, 50, 50, 2, 50,
                                             50, 50, 50, 50, 50, 50, 50, 49, 50, 1,  50, 50};
    CHECK(row.offsets[0] == 1 && row.offsets[1] == 32);
    CHECK(row.coefficients.size() == 2 * expected.size());
    CHECK(std::equal(expected.begin(), expected.end(), row.coefficients.begin()));
    CHECK(std::equal(expected.begin(), expected.end(), row.coefficients.begin() + expected.size()));
}

Writer active(const Codewords& cw, unsigned sequence, bool second_present = true) {
    Writer w(3);
    w.header(sequence, 0, 2);
    w.info(1, false, false, true, 2, {2, 9});
    if (second_present)
        w.info(0, false, false);
    else
        w.put(0, 1);
    for (unsigned dp = 0; dp < 2; ++dp) {
        for (unsigned ch = 0; ch < 5; ++ch) {
            for (unsigned delta : {dp ? 94u : 3u, dp ? 49u : 95u, dp ? 1u : 0u})
                cw.write(w, 0, ch == 1 ? delta : 0);
        }
    }
    if (second_present)
        for (unsigned ch = 0; ch < 5; ++ch)
            cw.write(w, 0, 0);
    return w;
}

Writer missing(unsigned seq, unsigned config = 0, unsigned count = 2) {
    Writer w(3);
    w.header(seq, config, count);
    for (unsigned i = 0; i < count; ++i)
        w.put(0, 1);
    return w;
}

void history_and_math(JocDecoder& d, const Codewords& cw) {
    d.reset();
    auto initial = missing(1022);
    auto first = decode(d, initial);
    CHECK(first.reset_history && first.objects.size() == 2);
    CHECK(!first.objects[0].matrix() && first.objects[0].coefficients.empty());
    auto w = active(cw, 1023);
    auto f = decode(d, w);
    CHECK(!f.reset_history);
    CHECK(f.objects[0].side_info_present);
    CHECK(f.objects[1].side_info_present);
    auto q = f.objects[0].coefficients;
    CHECK(q[3] == 51 && q[4] == 50 && q[5] == 50);
    CHECK(q[18] == 46 && q[19] == 95 && q[20] == 0);
    CHECK(f.objects[1].coefficients == std::vector<std::uint8_t>(5, 48));
    JocReconstructor math;
    std::array rows{f.objects[0].matrix().value(), f.objects[1].matrix().value()};
    CHECK(math.begin_frame(5, rows, 1) == JocReconstructionStatus::ok);
    std::vector<JocQmfSlot> input(24 * 5), output(24 * 2);
    for (unsigned ts = 0; ts < 24; ++ts)
        input[ts * 5 + 1].fill({1, -2});
    CHECK(math.process(input, output) == JocReconstructionStatus::ok);
    constexpr double step = 820.0 / 4096;
    CHECK(output[0][0] == std::complex<double>{});
    CHECK(output[4][0] == std::complex<double>(3 * step, -6 * step));
    CHECK(output[18][63] == std::complex<double>(-48 * step, 96 * step));

    auto next = missing(1);
    auto absent = decode(d, next);
    CHECK(!absent.reset_history && absent.objects.size() == 2);
    for (const auto& row : absent.objects) {
        CHECK(!row.side_info_present && !row.matrix());
        CHECK(row.data_points == 0 && row.coefficients.empty());
    }

    auto reactivated = active(cw, 2, false);
    auto again = decode(d, reactivated);
    CHECK(!again.reset_history && again.objects.size() == 2);
    CHECK(again.objects[0].matrix().has_value() && again.objects[0].coefficients == q);
    CHECK(!again.objects[1].matrix());
    for (unsigned seq : {7u, 0u}) {
        auto gap = missing(seq);
        auto cleared = decode(d, gap);
        CHECK(cleared.reset_history && !cleared.objects[0].matrix());
    }
    auto topology = missing(1, 3);
    CHECK(decode(d, topology).reset_history);
    auto fewer = missing(2, 3, 1);
    CHECK(decode(d, fewer).reset_history);
    d.reset();
    auto seek = missing(3, 3, 1);
    auto after_seek = decode(d, seek);
    CHECK(after_seek.reset_history && !after_seek.objects[0].matrix());
}

void configurations(JocDecoder& d, const Codewords& cw) {
    constexpr std::array<unsigned, 8> widths{1, 3, 5, 7, 9, 12, 15, 23};
    for (unsigned cfg = 0; cfg < 5; ++cfg) {
        const unsigned ch = cfg == 0 || cfg == 3 ? 5 : 7;
        for (unsigned b = 0; b < widths.size(); ++b) {
            Writer w;
            w.header(0, cfg, 16, 0, 7, 31);
            w.info(b, false, true);
            for (unsigned i = 1; i < 16; ++i)
                w.put(0, 1);
            for (unsigned i = 0; i < ch * widths[b]; ++i)
                cw.write(w, 1, i % 2 ? 190 : 7);
            auto f = decode(d, w);
            CHECK(f.channels == ch && f.downmix_config == cfg && f.objects.size() == 16);
            CHECK(f.clip_gain == 8.75 && f.objects[0].band_count == widths[b]);
            CHECK(f.objects[0].coefficients.size() == ch * widths[b]);
            const std::array r{f.objects[0].matrix().value()};
            JocReconstructor math;
            CHECK(math.begin_frame(ch, r, f.clip_gain) ==
                  JocReconstructionStatus::unsupported_clip_gain);
        }
    }
    Writer low;
    low.header(0, 0, 1, 0, 0, 1);
    low.put(0, 1);
    CHECK(decode(d, low).clip_gain == 1.0 + 1.0 / 512);
}

void error_paths(JocDecoder& d, const Codewords& cw) {
    d.reset();
    auto first = active(cw, 6);
    CHECK(decode(d, first).reset_history);
    auto w = active(cw, 7);
    w.finish();
    for (std::size_t n = 0; n < w.range().bit_count; ++n) {
        auto cut = w.range();
        cut.bit_count = n;
        auto r = d.decode(cut);
        CHECK(r.error == JocDecodeError::truncated && r.error_bit == cut.start_bit + n);
        CHECK(!r.consumed_bits && r.frame.objects.empty());
    }
    auto valid = missing(7);
    auto accepted = decode(d, valid);
    CHECK(!accepted.reset_history && !accepted.objects[0].matrix());
    const auto end = w.count;
    w.put(0, 8);
    auto extra = d.decode(w.range());
    CHECK(extra.error == JocDecodeError::invalid_padding && extra.error_bit == end);
    auto out = w.range();
    out.start_bit = std::numeric_limits<std::size_t>::max();
    CHECK(d.decode(out).error == JocDecodeError::invalid_range);

    auto bad = [&](unsigned config, unsigned count, unsigned ext, JocDecodeError err, unsigned offset) {
        Writer wire(3);
        wire.header(0, config, count, ext);
        wire.finish();
        auto r = d.decode(wire.range());
        CHECK(r.error == err && r.error_bit == wire.start + offset);
    };
    for (unsigned cfg : {5u, 6u, 7u})
        bad(cfg, 1, 0, JocDecodeError::reserved_downmix, 0);
    for (unsigned n : {17u, 64u})
        bad(0, n, 0, JocDecodeError::invalid_object_count, 3);
    for (unsigned ext = 1; ext < 8; ++ext)
        bad(0, 1, ext, JocDecodeError::unsupported_extension, 9);
    for (unsigned channels : {5u, 7u}) {
        Writer wire(5);
        wire.header(0, channels == 5 ? 0 : 1);
        wire.info(0, true, false);
        const auto index = wire.count;
        wire.put(channels, 3);
        wire.finish();
        auto r = d.decode(wire.range());
        CHECK(r.error == JocDecodeError::invalid_channel_index && r.error_bit == index);
    }
}

void run(JocCodebooks books) {
    auto d = JocDecoder::create(books);
    CHECK(d);
    Codewords cw(books);
    leaf_sweep(*d, cw);
    sparse_example(*d, cw);
    history_and_math(*d, cw);
    configurations(*d, cw);
    error_paths(*d, cw);
}
} // namespace

int main() try {
    Trees trees;
    for (unsigned i = 0; i < 6; ++i)
        make_tree(trees[i], 0, alphabet[i]);
    // Reversing VEC leaf labels gives each precision distinct MTX and VEC codewords.
    for (unsigned i : {2u, 3u})
        for (auto& node : trees[i])
            for (int& child : node)
                if (child < 0)
                    child = -static_cast<int>(alphabet[i]) - child - 1;
    run(views(trees));
    std::cout << "Synthetic JOC codebooks verified\n";
    auto independent = JocDecoder::create(views(trees));
    auto codes = Codewords(views(trees));
    for (int invalid : {0, 95, std::numeric_limits<int>::min(), trees[0][0][1], 1}) {
        auto malformed = trees;
        if (invalid == 1)
            malformed[0][1][0] = 1;
        else
            malformed[0][0][0] = invalid;
        CHECK(!JocDecoder::create(views(malformed)));
    }
    trees = {};
    CHECK(!JocDecoder::create(views(trees)));
    auto w = active(codes, 1);
    CHECK(decode(*independent, w).objects[0].coefficients[3] == 51);
#ifdef OOA_TEST_ETSI_HEADER
    using namespace ooa::etsi_ts103420;
    run({joc_huff_code_coarse_generic, joc_huff_code_fine_generic, joc_huff_code_coarse_coeff_sparse,
         joc_huff_code_fine_coeff_sparse, joc_huff_code_5ch_pos_index_sparse,
         joc_huff_code_7ch_pos_index_sparse});
    std::cout << "ETSI Annex A codebooks verified\n";
#endif
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
