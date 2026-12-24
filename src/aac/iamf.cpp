// SPDX-License-Identifier: Apache-2.0
#include "channels.hpp"
#include "filterbank.hpp"

extern "C" {
#include <IAMF_defines.h>
#include <aac_multistream_decoder.h>
}

#include <memory>
#include <vector>

// libiamf supplies coupled streams first, then single channels. The ASC
// describes the common sampling clock, the element defines the plane order.
struct AacMsDecoder {
    ooa::aac::Filterbank bank;
    std::vector<ooa::aac::Decoder> decoders;
    std::size_t coupled{};
};

extern "C" aac_ms_decoder_t* aac_multistream_decoder_open(uint8_t* config, uint32_t size,
        int streams, int coupled_streams, uint32_t, int* error) try {
    if (size < 2 || streams <= 0 || coupled_streams < 0 || coupled_streams > streams) {
        *error = IAMF_ERR_BAD_ARG;
        return nullptr;
    }
    const auto index = ((config[0] & 7u) << 1) | (config[1] >> 7);
    if (index > 12 || (config[0] >> 3) != 2 || (config[1] & 0x7f) != 0x10) {
        *error = IAMF_ERR_BAD_ARG;
        return nullptr;
    }
    auto state = std::make_unique<AacMsDecoder>();
    state->coupled = static_cast<std::size_t>(coupled_streams);
    state->decoders.reserve(static_cast<std::size_t>(streams));
    for (int i = 0; i < streams; ++i)
        state->decoders.emplace_back(state->bank, index, i < coupled_streams ? 2u : 1u, static_cast<unsigned>(i));
    *error = IAMF_OK;
    return state.release();
} catch (const std::bad_alloc&) {
    *error = IAMF_ERR_ALLOC_FAIL;
    return nullptr;
} catch (...) {
    *error = IAMF_ERR_INTERNAL;
    return nullptr;
}

extern "C" int aac_multistream_decode(aac_ms_decoder_t* state, uint8_t* data[], uint32_t sizes[],
                                        void* pcm, uint32_t frame_size) {
    if (!data[0]) return 0; // flush: all overlap is carried in the coded frames
    if (frame_size != 1024) return IAMF_ERR_BAD_ARG;
    auto* plane = static_cast<float*>(pcm);
    for (std::size_t i = 0; i < state->decoders.size(); ++i) {
        const auto length = (i < state->coupled ? 2u : 1u) * frame_size;
        if (!data[i] || !state->decoders[i].decode({data[i], sizes[i]}, {plane, length}))
            return IAMF_ERR_INVALID_PACKET;
        plane += length;
    }
    return static_cast<int>(frame_size);
}

extern "C" void aac_multistream_decoder_close(aac_ms_decoder_t* state) { delete state; }

extern "C" int aac_multistream_decoder_get_delay(aac_ms_decoder_t*) { return 0; }
