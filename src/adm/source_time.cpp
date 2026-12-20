// SPDX-License-Identifier: Apache-2.0
#include "xml_arena.hpp"

#include <algorithm>
#include <utility>

namespace ooa::adm_detail {
namespace {

// BS.2076-2 §5.11 recommends five digits for long times. BS.2076-3 §5.13
// and BS.2125-1 §A1.4.7.1 require five decimal places and equal widths for
// the numerator and denominator of long sample times.
enum class TimeFormat { decimal_only, adm_v2_long, strict };

ExactSeconds parse_time(std::string_view text, bool short_form, TimeFormat format,
                        const XmlLimits& limits, XmlLocation where) {
    using Integer = boost::multiprecision::cpp_int;
    const auto invalid = [&] { return XmlError(XmlErrorKind::invalid, where, "invalid ADM time"); };
    const auto digits = [&](std::string_view s) {
        if (s.empty() || !std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; }))
            throw invalid();
        if (s.size() > limits.max_time_digits)
            throw XmlError(XmlErrorKind::resource_limit, where, "ADM time digit budget");
        Integer result{};
        for (const char c : s)
            result = result * 10 + (c - '0');
        return result;
    };

    auto fraction = text;
    Integer whole{};
    if (!short_form) {
        if (text.size() < 10 || text[2] != ':' || text[5] != ':' || text[8] != '.')
            throw invalid();
        const auto hours = digits(text.substr(0, 2));
        const auto minutes = digits(text.substr(3, 2));
        const auto seconds = digits(text.substr(6, 2));
        if (minutes >= 60 || seconds >= 60)
            throw invalid();
        whole = hours * 3600 + minutes * 60 + seconds;
        fraction.remove_prefix(9);
    }

    auto sep = fraction.find('S');
    Integer numerator, denominator;
    if (sep != fraction.npos) {
        if (format == TimeFormat::decimal_only)
            throw invalid();
        const auto num = fraction.substr(0, sep);
        const auto den = fraction.substr(sep + 1);
        numerator = digits(num);
        denominator = digits(den);
        if (!denominator || (!short_form && numerator >= denominator))
            throw invalid();
        if (!short_form && format == TimeFormat::strict && num.size() != den.size())
            throw invalid();
    } else {
        if (short_form) {
            sep = fraction.find('.');
            if (sep == fraction.npos)
                throw invalid();
            whole = digits(fraction.substr(0, sep));
            fraction.remove_prefix(sep + 1);
        }
        if (format != TimeFormat::adm_v2_long && fraction.size() < 5)
            throw invalid();
        numerator = digits(fraction);
        denominator = 1;
        for (std::size_t i = 0; i < fraction.size(); ++i)
            denominator *= 10;
    }
    return ExactSeconds(whole * denominator + numerator, denominator);
}

} // namespace

SourceTime parse_source_time(std::string_view text, bool short_form, unsigned version,
                             const XmlLimits& limits, XmlLocation where) {
    const auto format = version < 2 ? TimeFormat::decimal_only
                        : version == 2 && !short_form ? TimeFormat::adm_v2_long
                                                      : TimeFormat::strict;
    auto seconds = parse_time(text, short_form, format, limits, where);
    return {std::string(text), std::move(seconds), where};
}

ExactSeconds parse_frame_time(std::string_view text, bool allow_short_decimal, const XmlLimits& limits,
                              XmlLocation where) {
    // BS.2125-1 Table 9 permits a sample count even for frameFormat.start.
    const bool short_form = text.find(':') == text.npos && (allow_short_decimal || text.find('S') != text.npos);
    return parse_time(text, short_form, TimeFormat::strict, limits, where);
}

} // namespace ooa::adm_detail
