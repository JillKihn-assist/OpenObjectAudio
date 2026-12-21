// SPDX-License-Identifier: Apache-2.0
// Offline probe for the pinned MediaInfoLib 26.12 build. Input is the
// continuous compressed stream, without burst or container information.
#include "MediaInfo/Setup.h"
#include "MediaInfo/Audio/File_DtsUhd.h"
#include "MediaInfo/MediaInfo_Config_MediaInfo.h"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <vector>

class Probe : public MediaInfoLib::File_DtsUhd {
public:
    bool scan(const std::vector<uint8_t>& data, size_t length) {
        Open_Buffer_Init(data.size());
        Buffer = data.data();
        Buffer_Size = data.size();
        Buffer_Offset = 0;
        while (Buffer_Offset < length) {
            Element_Offset = 0;
            if (!FrameSynchPoint_Test(Buffer_Offset != 0) || !Synched) return false;
            const auto physical = FrameSize;

            // Header_Parse supplies the remaining buffer to FTOC, which
            // overwrites FrameSize with the logical audio extent.
            Element_Offset = 0;
            Element_Size = Buffer_Size - Buffer_Offset;
            FrameSize = static_cast<uint32_t>(Element_Size);
            if (FTOC() != 0 || !VBRSmoothingBufferEnabled) return false;
            std::cout << Buffer_Offset << ' ' << physical << ' ' << FrameSize << ' '
                      << SyncFrameFlag << ' ' << FrameDuration << ' ' << ClockRateInHz
                      << ' ' << SampleRate << '\n';
            Buffer_Offset += physical;
        }
        return Buffer_Offset == length;
    }
};

int main() {
    std::vector<uint8_t> data(std::istreambuf_iterator<char>(std::cin), {});
    const auto length = data.size();
    if (!length || length > UINT32_MAX / 2) return 1;
    // One repeat supplies a following FTOC and enough lookahead for the
    // logical extent check even when the final physical AU is very short.
    data.resize(length * 2);
    std::copy_n(data.data(), length, data.data() + length);
    MediaInfoLib::Config.Init();
    MediaInfoLib::MediaInfo_Config_MediaInfo config;
    Probe probe;
    probe.Init(&config, nullptr);
    return probe.scan(data, length) ? 0 : 1;
}
