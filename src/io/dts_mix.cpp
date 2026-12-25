// SPDX-License-Identifier: Apache-2.0
#include "io_render.hpp"
#include "dts_error.hpp"
#include "../dts/external_mix.hpp"

namespace ooa::io {

void dts_mix(const std::filesystem::path& path, const ooa_io_dts_mix_config& config, const PcmSink& sink) try {
    if (config.presentation > 7 || config.external_presentation > 7 || config.drc_percent > 100)
        fail(OOA_INVALID_ARGUMENT, "dts_mix", "expected presentations 0..7 and DRC 0..100");
    if (config.external_path ? !*config.external_path : config.external_presentation != 0)
        fail(OOA_INVALID_ARGUMENT, "dts_mix", "missing external DTS path");

    std::optional<unsigned> stream;
    if (config.stream != OOA_IO_AUTO_STREAM) stream = config.stream;
    dts::CodedInput input(path, stream);
    std::optional<dts::ExternalMix> external;
    if (config.external_path) {
        const std::string_view utf8(config.external_path);
        const std::filesystem::path source(std::u8string(utf8.begin(), utf8.end()));
        const auto status = std::filesystem::status(source);
        if (!std::filesystem::exists(status)) fail(OOA_NOT_FOUND, "dts_mix", "external DTS file not found");
        if (!std::filesystem::is_regular_file(status))
            fail(OOA_INVALID_ARGUMENT, "dts_mix", "expected a local regular external DTS file");
        external.emplace(source, config.external_presentation, config.drc_percent);
    }

    dts::ExssMixDecoder decoder(config.presentation, config.drc_percent, true);
    dts::PcmStream pcm(input, decoder, config.preroll);
    std::vector<std::uint32_t> roles;
    while (auto block = pcm.pull()) {
        if (external) external->mix(block, decoder.preroll_frames());
        if (roles.empty())
            for (const auto role : pcm.roles) roles.push_back(static_cast<std::uint32_t>(role));
        sink(pcm.rate, roles, block.pcm);
    }
    if (external) external->drain();
} catch (const dts::FileError& error) {
    dts_failure(error, "dts_mix");
}

} // namespace ooa::io
