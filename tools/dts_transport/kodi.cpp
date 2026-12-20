// SPDX-License-Identifier: Apache-2.0
// Feed complete AUs and a repetition period to Kodi's unmodified audio packer.
#include "AEBitstreamPacker.h"
#include "AEStreamInfo.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char** argv) {
    if (argc < 3) return 1;
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
#endif
    const auto period = std::stoul(argv[1]);
    if (period < 512 || period > MAX_IEC61937_PACKET / 4) return 1;
    CAEStreamInfo info{};
    info.m_type = period == 2048 ? CAEStreamInfo::STREAM_TYPE_DTSHD : CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
    info.m_dtsPeriod = static_cast<unsigned>(period);
    CAEBitstreamPacker packer;
    for (int i = 2; i < argc; ++i) {
        const auto size = std::stoul(argv[i]);
        // The 21.3 packer swaps whole words, with 12 bytes of wrapper after the preamble.
        if (!size || size % 2 || size > period * 4 - 20) return 1;
        std::vector<std::uint8_t> au(size);
        if (std::fread(au.data(), 1, size, stdin) != size) return 1;
        packer.Pack(info, au.data(), static_cast<int>(size));
        if (packer.GetSize() != period * 4 ||
            std::fwrite(packer.GetBuffer(), 1, packer.GetSize(), stdout) != packer.GetSize()) return 1;
    }
    return std::getchar() != EOF || std::ferror(stdin) || std::fflush(stdout);
}
