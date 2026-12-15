// SPDX-License-Identifier: Apache-2.0
#include "lbr_lfe.hpp"

#include <algorithm>

namespace ooa::dts::lbr {
namespace {

// OOA sets the passband edge to 16% of the decimated sample rate,
// e.g. 120 Hz at 750 Hz. Reproduce each ratio F independently with
// scipy.signal.ellip(10, .01, 102, .32 / F, output="sos").
// Factor the first gain out so each numerator is 1 + b1 z^-1 + z^-2.
struct Section { double b1, a1, a2; };
struct Filter { double gain; Section sections[5]; };
constexpr Filter x16{7.941141319575153e-6, {
    {-1.7591065014051910, -1.9449351748972339, 0.9458549889152630},
    {-1.9679826153426101, -1.9543025427956726, 0.9560668925472525},
    {-1.9854771086262315, -1.9675341060988079, 0.9704270496327480},
    {-1.9900108527345481, -1.9799807569415442, 0.9837771939126000},
    {-1.9914356985760684, -1.9906306569397185, 0.9949049712109972},
}};
constexpr Filter x32{7.796020035003814e-6, {
    {-1.9369584458642961, -1.9723248513682130, 0.9725578867925049},
    {-1.9919512774651005, -1.9773415752744203, 0.9777874914046654},
    {-1.9963611585716050, -1.9843702323633787, 0.9850988951474508},
    {-1.9974992610286084, -1.9908985562243930, 0.9918517424943253},
    {-1.9978565387154799, -1.9963775441546718, 0.9974478168764088},
}};
constexpr Filter x64{7.831601294329620e-6, {
    {-1.9840530505043430, -1.9861257412811282, 0.9861843979533714},
    {-1.9979850266187991, -1.9887193757321104, 0.9888314729124004},
    {-1.9990897808226731, -1.9923381729407645, 0.9925210223520363},
    {-1.9993745991316509, -1.9956782788141183, 0.9959170751361398},
    {-1.9994639853566805, -1.9984551562191017, 0.9987229159780222},
}};

} // namespace

void Lfe::decode(Bytes chunk, unsigned bits, std::span<float> pcm) {
    const bool wide = bits == 24;
    const unsigned width = wide ? 6 : 4;
    // Apply the Table 9-36 ratio on the output clock. This gives 64 codes
    // normally and 96 with the 3/2 duration modifier in E.2.2.3.2.
    // §9.6.5.2's fixed 64x yields shorter chunks below 28 kHz.
    const auto bytes = [&](std::size_t codes) { return bits / 8 + 1 + codes * width / 8; };
    const unsigned table_factor = pcm.size() < 2048 ? 16 : pcm.size() < 4096 ? 32 : 64;
    const unsigned factor = chunk.size() == bytes(pcm.size() / 64) ? 64 : table_factor;
    const auto count = pcm.size() / factor;
    if (chunk.size() != bytes(count)) throw std::string_view("invalid_dts_lbr_lfe_size");

    // Tables 9-36 and 9-37. Both predictor and residual use sign-magnitude.
    Bits data(chunk);
    const auto magnitude = data.read(bits - 1);
    const auto scale = (1 << (bits - 1)) - 1;
    double predictor = static_cast<double>(magnitude) / (data.read(1) ? -scale : scale);
    auto index = static_cast<int>(data.read(8));
    const auto steps = wide ? std::span<const double>(tables::lfeStep24) : tables::lfeStep16;
    const auto changes = wide ? std::span<const int>(tables::lfeDelta24) : tables::lfeDelta16;
    const auto last = static_cast<int>(steps.size()) - 1;
    if (index > last) throw std::string_view("invalid_dts_lbr_lfe_index");
    if (factor_ && factor_ != factor) throw std::string_view("unsupported_dts_lbr_lfe_ratio_change");
    factor_ = factor;

    const auto& filter = factor == 16 ? x16 : factor == 32 ? x32 : x64;
    const double gain = filter.gain * factor * (32767.0 / 32768.0);
    auto out = pcm.begin();
    for (std::size_t i = 0; i < count; ++i) {
        const auto code = data.read(width - 1);
        const auto step = steps[static_cast<unsigned>(index)];
        const auto delta = (code + 0.5) * step / (wide ? 16 : 4);
        predictor = std::clamp(predictor + (data.read(1) ? -delta : delta), -1.3, 1.3);
        index = std::clamp(index + changes[code], 0, last);

        // Zero-stuff each low-rate sample, then apply the continuous IIR
        // in transposed direct form II. Preserve headroom in float PCM.
        for (unsigned phase = 0; phase < factor; ++phase) {
            double x = phase == 0 ? predictor * gain : 0.0;
            for (std::size_t j = 0; j < history_.size(); ++j) {
                const auto [b1, a1, a2] = filter.sections[j];
                auto& [d1, d2] = history_[j];
                const auto y = x + d1;
                d1 = b1 * x - a1 * y + d2;
                d2 = x - a2 * y;
                x = y;
            }
            *out++ = static_cast<float>(x);
        }
    }
}

} // namespace ooa::dts::lbr
