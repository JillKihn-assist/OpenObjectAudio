// SPDX-License-Identifier: Apache-2.0
// Kodi 21.3 uses a three-frame repetition period for its DTS pause bursts.
#include "AEPackIEC61937.h"

#include <array>
#include <bit>
#include <cstdio>
#include <string>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char** argv) {
    static_assert(std::endian::native == std::endian::little);
    if (argc != 5) return 1;
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
#endif
    const auto lanes = std::stoul(argv[1]);
    const auto carrier = std::stoul(argv[2]);
    const auto audio = std::stoul(argv[3]);
    const auto millis = std::stoul(argv[4]);
    if ((lanes != 2 && lanes != 8) || carrier < 128000 || carrier > 192000 || audio > 192000) return 1;
    alignas(uint16_t) std::array<uint8_t, MAX_IEC61937_PACKET> bytes;
    const auto size = CAEPackIEC61937::PackPause(bytes.data(), static_cast<unsigned>(millis),
                                                 static_cast<unsigned>(lanes * 2),
                                                 static_cast<unsigned>(carrier), 3, static_cast<unsigned>(audio));
    if (size <= 0) return 1;
    const auto length = static_cast<std::size_t>(size);
    return std::fwrite(bytes.data(), 1, length, stdout) != length || std::fflush(stdout);
}
