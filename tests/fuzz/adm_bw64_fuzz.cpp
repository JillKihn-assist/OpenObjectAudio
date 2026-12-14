// SPDX-License-Identifier: Apache-2.0
// BW64, RF64 and RIFF containers (ITU-R BS.2088) as AdmReader opens them:
// chunk walk, ds64 sizes, fmt, CHNA, AXML and PCM. The last input byte sets
// how many frames each read asks for; the rest is the file.
#include "adm_fuzz.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0)
        return 0;
    ooa::fuzz::exercise_adm(std::string(reinterpret_cast<const char*>(data), size - 1), data[size - 1]);
    return 0;
}
