// SPDX-License-Identifier: Apache-2.0
#include <ooa/transport.h>

#include <ooa/dts_hd_burst.hpp>
#include <ooa/eac3_access_unit.hpp>
#include <ooa/truehd_mat.hpp>

#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct ooa_transport {
    enum class State { open, finished, failed } state{};
    decltype(&ooa::pack_iec61937_ac3) pack{};
    std::unique_ptr<ooa::TruehdMatPacker> mat;
    std::vector<ooa::Iec61937Burst> bursts;
    std::string error;
    std::uint64_t offset{};
    std::uint32_t carrier_rate_hz{};
    std::uint8_t ac3_blocks{};
};

namespace {
using State = ooa_transport::State;

ooa_transport_status OOA_TRANSPORT_CALL create(std::uint32_t format, ooa_transport** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = nullptr;
    try {
        auto handle = std::make_unique<ooa_transport>();
        switch (format) {
        case OOA_TRANSPORT_AC3: handle->pack = ooa::pack_iec61937_ac3; break;
        case OOA_TRANSPORT_DTS_CORE: handle->pack = ooa::pack_iec61937_dts_core; break;
        case OOA_TRANSPORT_DTS_HD: handle->pack = ooa::pack_iec61937_dts_hd; break;
        case OOA_TRANSPORT_TRUEHD_MAT: handle->mat = std::make_unique<ooa::TruehdMatPacker>(); break;
        default: return OOA_TRANSPORT_INVALID_ARGUMENT;
        }
        *out = handle.release();
        return OOA_TRANSPORT_OK;
    } catch (const std::bad_alloc&) {
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    } catch (...) {
        return OOA_TRANSPORT_INTERNAL_ERROR;
    }
}

// Empty input is reserved for finish. The MAT packer tracks stream offsets,
// while the one-shot packers report offsets relative to the submitted AU.
ooa_transport_status process(ooa_transport& h, std::span<const std::uint8_t> au,
                             ooa_transport_result& out) noexcept {
    if (h.state == State::failed) return OOA_TRANSPORT_INVALID_STATE;
    if (h.state == State::finished)
        return au.empty() ? OOA_TRANSPORT_OK : OOA_TRANSPORT_INVALID_STATE;
    try {
        const auto reject = [&](std::string_view message, std::uint64_t offset) {
            h.state = State::failed;
            h.error = message;
            out.error = h.error.c_str();
            out.error_offset = offset;
            return OOA_TRANSPORT_REJECTED;
        };
        h.bursts.clear();
        if (h.mat) {
            auto result = au.empty() ? h.mat->finish() : h.mat->push(au);
            if (!result.error.empty()) return reject(result.error, result.byte_offset);
            h.bursts = std::move(result.bursts);
        } else if (!au.empty()) {
            auto result = h.pack(au);
            if (!result.error.empty()) return reject(result.error, h.offset + result.byte_offset);
            if (h.carrier_rate_hz && h.carrier_rate_hz != result.burst.carrier_rate_hz)
                return reject("carrier rate changed", h.offset);
            if (h.pack == ooa::pack_iec61937_ac3) {
                // The packer validated every syncframe in this AU. IEC 61937-3
                // §5.3.3 also fixes the syncframe block count across bursts.
                const auto blocks = ooa::parse_eac3_syncframe_header(au).header.audio_blocks;
                if (h.ac3_blocks && h.ac3_blocks != blocks)
                    return reject("E-AC-3 syncframe block count changed", h.offset);
                h.ac3_blocks = blocks;
            }
            h.carrier_rate_hz = result.burst.carrier_rate_hz;
            h.bursts.push_back(std::move(result.burst));
            h.offset += au.size();
        }
        if (au.empty()) h.state = State::finished;
        for (const auto& burst : h.bursts) {
            out.bursts[out.burst_count++] = {
                burst.bytes.data(), static_cast<std::uint32_t>(burst.bytes.size()),
                burst.carrier_rate_hz, burst.carrier_channels, burst.carrier_frames, burst.pc, burst.pd};
        }
        return OOA_TRANSPORT_OK;
    } catch (const std::bad_alloc&) {
        h.state = State::failed;
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    } catch (...) {
        h.state = State::failed;
        return OOA_TRANSPORT_INTERNAL_ERROR;
    }
}

ooa_transport_status OOA_TRANSPORT_CALL push(ooa_transport* handle, const std::uint8_t* au,
                                             std::uint32_t size, ooa_transport_result* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle || !au || !size) return OOA_TRANSPORT_INVALID_ARGUMENT;
    return process(*handle, {au, size}, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL finish(ooa_transport* handle, ooa_transport_result* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle) return OOA_TRANSPORT_INVALID_ARGUMENT;
    return process(*handle, {}, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL reset(ooa_transport* handle) noexcept {
    if (!handle) return OOA_TRANSPORT_INVALID_ARGUMENT;
    if (handle->mat) handle->mat->reset();
    handle->state = State::open;
    handle->offset = 0;
    handle->carrier_rate_hz = 0;
    handle->ac3_blocks = 0;
    handle->bursts.clear();
    handle->error.clear();
    return OOA_TRANSPORT_OK;
}

void OOA_TRANSPORT_CALL destroy(ooa_transport* handle) noexcept {
    delete handle;
}
} // namespace

extern "C" OOA_TRANSPORT_PUBLIC ooa_transport_status OOA_TRANSPORT_CALL
ooa_transport_get_api(std::uint32_t major, std::uint32_t minor, std::uint32_t size, void* out) {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    if (major != OOA_TRANSPORT_ABI_MAJOR || minor > OOA_TRANSPORT_ABI_MINOR || size < sizeof(ooa_transport_api_v1))
        return OOA_TRANSPORT_ABI_MISMATCH;
    const ooa_transport_api_v1 api{sizeof(ooa_transport_api_v1), OOA_TRANSPORT_ABI_MAJOR,
                                   OOA_TRANSPORT_ABI_MINOR, create, push, finish, reset, destroy};
    std::memcpy(out, &api, sizeof(api));
    return OOA_TRANSPORT_OK;
}
