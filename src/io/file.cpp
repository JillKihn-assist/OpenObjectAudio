// SPDX-License-Identifier: Apache-2.0
#include "playback.hpp"
#include "file_identity.hpp"

#include <cstring>
#include <filesystem>
#include <limits>
#include <string_view>

namespace fs = std::filesystem;
namespace ooa::io {
namespace {

void record(ooa_io_error* out, const char* operation, const char* message,
            std::optional<uint64_t> offset = std::nullopt, const Failure* diagnostic = nullptr) noexcept {
    if (!out) return;
    out->written_size = out->required_size = sizeof(*out);
    out->offset_known = offset.has_value();
    out->source_byte_offset = offset.value_or(0);
    out->core_known = diagnostic && diagnostic->stage.has_value();
    out->core_stage = out->core_known ? *diagnostic->stage : 0;
    out->detail = diagnostic ? diagnostic->detail : 0;
    out->bit_known = diagnostic && diagnostic->bit.has_value();
    out->source_bit_offset = out->bit_known ? *diagnostic->bit : 0;
    const auto copy = [](auto& field, std::string_view text) {
        auto n = std::min(text.size(), sizeof(field) - 1);
        while (n && n < text.size() && (static_cast<unsigned char>(text[n]) & 0xc0) == 0x80) --n;
        std::memcpy(field, text.data(), n);
        field[n] = 0;
    };
    copy(out->operation, operation);
    copy(out->message, message);
}

template<class F>
ooa_status call(ooa_io_error* error, const char* operation, F action) noexcept {
    if (error && error->struct_size < sizeof(*error)) return OOA_BUFFER_TOO_SMALL;
    try {
        return action();
    } catch (const Failure& e) {
        record(error, e.operation.c_str(), e.message.c_str(), e.offset, &e);
        return e.status;
    } catch (const cli::InputError& e) {
        record(error, e.stage, e.what(), e.offset);
        return e.status;
    } catch (const std::bad_alloc&) {
        record(error, operation, "out of memory");
        return OOA_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        record(error, operation, e.what());
        return OOA_IO_ERROR;
    } catch (...) {
        record(error, operation, "file operation failed");
        return OOA_DEPENDENCY_ERROR;
    }
}

ooa_api_v1 bind_core(ooa_io_core core) {
    if (!core) fail(OOA_INVALID_ARGUMENT, "ooa_get_api", "missing core entry point");
    ooa_api_v1 api{};
    const auto status = core(OOA_ABI_MAJOR, 6, sizeof(api), &api);
    if (status != OOA_OK) fail(status, "ooa_get_api", "core API unavailable");
    if (api.abi_major != OOA_ABI_MAJOR || api.abi_minor < 6 ||
        api.written_size < offsetof(ooa_api_v1, renderer_drain_audio) + sizeof(api.renderer_drain_audio))
        fail(OOA_ABI_MISMATCH, "ooa_get_api", "incomplete core API");
    return api;
}

fs::path absolute_path(std::string_view utf8) {
    return fs::absolute(fs::path(std::u8string(utf8.begin(), utf8.end())));
}

fs::path local_path(const char* path) {
    if (!path || !*path) fail(OOA_INVALID_ARGUMENT, "open_input", "missing input path");
    auto source = absolute_path(path);
    if (!fs::exists(source)) fail(OOA_NOT_FOUND, "open_input", "input file not found");
    return source;
}

void validate(const ooa_io_config* config, ooa_io_info* info) {
    if (!config || config->struct_size < sizeof(*config) || config->programme > 7 || !info)
        fail(OOA_INVALID_ARGUMENT, "configure", "expected a file configuration and programme 0..7");
    if (info->struct_size < sizeof(*info)) fail(OOA_BUFFER_TOO_SMALL, "configure", "short file info");
}

void require_feature(const ooa_api_v1& api, uint32_t feature, const char* name) {
    auto query = sized<ooa_capability_query>();
    query.feature = feature;
    auto info = sized<ooa_capability_info>();
    const auto status = api.query_capability(&query, &info);
    if (status != OOA_OK || !info.supported)
        fail(status == OOA_OK ? OOA_UNSUPPORTED : status, "query_capability", name);
}

} // namespace
} // namespace ooa::io

struct ooa_pcm_cursor {
    ooa_api_v1 api;
    fs::path path;
    ooa::io::FileIdentity source_id = ooa::io::FileIdentity::read(path);
    ooa_io_config config;
    std::unique_ptr<ooa::io::Playback> playback;

    ooa_pcm_cursor(ooa_io_core core, const char* source, ooa_io_config options)
        : api(ooa::io::bind_core(core)), path(ooa::io::local_path(source)), config(options) {
        using namespace ooa::io;
        require_feature(api, OOA_CAP_JOC, "JOC decoder unavailable");
        if (config.layout == OOA_BINAURAL)
            require_feature(api, OOA_CAP_OAMD_BINAURAL, "OAMD headphone renderer unavailable");
        else
            require_feature(api, OOA_CAP_OAMD_RENDER, "OAMD renderer unavailable");
        playback = std::make_unique<Playback>(api, path, config);
        source_id.verify(path);
        config.stream = playback->info().stream;
    }
};

namespace ooa::io {
namespace {

ooa_status OOA_CALL inspect(ooa_io_core core, const char* path, const ooa_io_probe_config* config,
                             ooa_io_error* error) {
    return call(error, "probe", [&] {
        if (!config || config->struct_size < sizeof(*config) ||
            (!config->on_stream && !config->on_programme) || config->programme_known > 1 ||
            (config->programme_known && (!config->on_programme || config->programme > 7)))
            fail(OOA_INVALID_ARGUMENT, "probe", "invalid probe configuration");
        bind_core(core);
        probe(local_path(path), *config);
        return OOA_OK;
    });
}

ooa_status OOA_CALL open_cursor(ooa_io_core core, const char* path, const ooa_io_config* config,
                                 ooa_pcm_cursor** out, ooa_io_info* info, ooa_io_error* error) {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    return call(error, "open", [&] {
        validate(config, info);
        auto cursor = std::make_unique<ooa_pcm_cursor>(core, path, *config);
        *info = cursor->playback->info();
        *out = cursor.release();
        return OOA_OK;
    });
}

ooa_status OOA_CALL read(ooa_pcm_cursor* cursor, const ooa_audio_buffer* buffer, ooa_io_block* block,
                          ooa_io_error* error) {
    return call(error, "read", [&] {
        if (!cursor || !buffer || buffer->struct_size < sizeof(*buffer) || !block)
            fail(OOA_INVALID_ARGUMENT, "read", "missing cursor, buffer or block");
        if (block->struct_size < sizeof(*block) || !buffer->frame_capacity)
            fail(OOA_BUFFER_TOO_SMALL, "read", "empty buffer or short output header");
        auto& player = *cursor->playback;
        if (buffer->channel_count != player.info().channels || !buffer->planes)
            fail(OOA_INVALID_ARGUMENT, "read", "output planes do not match layout");
        for (uint32_t i = 0; i < buffer->channel_count; ++i)
            if (!buffer->planes[i] || (buffer->sample_strides && !buffer->sample_strides[i]))
                fail(OOA_INVALID_ARGUMENT, "read", "invalid output plane or stride");
        block->written_size = block->required_size = sizeof(*block);
        block->start_sample = player.position();
        block->frames = player.take(buffer->frame_capacity, [&](auto planes, uint32_t offset, uint32_t count) {
            for (uint32_t i = 0; i < buffer->channel_count; ++i) {
                const float* src = planes[i].data + offset;
                float* dst = buffer->planes[i];
                const size_t stride = buffer->sample_strides ? buffer->sample_strides[i] : 1;
                if (stride == 1) std::copy_n(src, count, dst);
                else for (uint32_t j = 0; j < count; ++j) dst[j * stride] = src[j];
            }
        });
        return block->frames ? OOA_OK : OOA_END;
    });
}

ooa_status OOA_CALL seek(ooa_pcm_cursor* cursor, uint64_t sample, ooa_io_cancel cancel, void* user,
                          ooa_io_error* error) {
    return call(error, "seek", [&] {
        if (!cursor) fail(OOA_INVALID_ARGUMENT, "seek", "missing cursor");
        check_cancel(cancel, user);
        cursor->source_id.verify(cursor->path);
        if (cursor->playback->seek_buffered(sample)) return OOA_OK;
        // JOC has no public decoder snapshot. Replay from the first AU to
        // reconstruct both predictor and filter history before swapping.
        auto candidate = std::make_unique<Playback>(cursor->api, cursor->path, cursor->config, cancel, user);
        candidate->skip_to(sample, cancel, user);
        check_cancel(cancel, user);
        cursor->source_id.verify(cursor->path);
        cursor->playback.swap(candidate);
        return OOA_OK;
    });
}

void OOA_CALL close_cursor(ooa_pcm_cursor* cursor) { delete cursor; }

ooa_status OOA_CALL render_file(ooa_io_core core, const char* path, const char* output, const ooa_io_config* config,
                                 uint64_t start, uint64_t count, ooa_io_info* info, ooa_io_error* error) {
    return call(error, "render_file", [&] {
        validate(config, info);
        if (!output || !*output || !count || (count != OOA_IO_ALL_FRAMES && count > UINT64_MAX - start))
            fail(OOA_INVALID_ARGUMENT, "render_file", "invalid destination or sample range");
        const auto dst = absolute_path(output);
        cli::Outputs outputs(dst, false);
        const auto stage = outputs.stage(dst);
        ooa_pcm_cursor cursor(core, path, *config);
        auto& player = *cursor.playback;
        player.skip_to(start);
        const auto& format = player.info();
        std::vector<uint32_t> roles;
        if (format.layout != OOA_BINAURAL)
            for (uint32_t i = 0; i < format.channels; ++i) roles.push_back(format.speakers[i].role);
        cli::WaveFile wave(stage, format.sample_rate, format.channels, cli::ordered_mask(roles));
        const auto append = [&](auto planes, uint32_t offset, uint32_t n) { wave.append(planes, offset, n); };
        while (count) {
            const auto n = player.take(count, append);
            if (!n) {
                if (count != OOA_IO_ALL_FRAMES) fail(OOA_INVALID_ARGUMENT, "render_file", "range beyond EOF");
                break;
            }
            if (count != OOA_IO_ALL_FRAMES) count -= n;
        }
        wave.close();
        outputs.publish();
        *info = format;
        info->frame_count_known = 1;
        info->frame_count = player.position() - start;
        return OOA_OK;
    });
}

} // namespace
} // namespace ooa::io

extern "C" OOA_IO_PUBLIC ooa_status OOA_CALL ooa_io_get_api(uint32_t major, uint32_t minor,
                                                             uint32_t capacity, void* out) {
    using namespace ooa::io;
    if (!out) return OOA_INVALID_ARGUMENT;
    if (major != OOA_IO_ABI_MAJOR || minor > OOA_IO_ABI_MINOR) return OOA_ABI_MISMATCH;
    if (capacity < sizeof(ooa_io_api_v1)) return OOA_BUFFER_TOO_SMALL;
    const ooa_io_api_v1 api{OOA_IO_ABI_MAJOR, OOA_IO_ABI_MINOR, sizeof(ooa_io_api_v1),
                             inspect, open_cursor, ooa::io::read, seek, close_cursor, render_file};
    std::memcpy(out, &api, sizeof(api));
    return OOA_OK;
}
