// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <adm/document.hpp>
#include <adm/elements.hpp>
#include <adm/parse.hpp>

#include <memory>
#include <sstream>
#include <stdexcept>

namespace {

void check(bool condition, const char* description) {
    if (!condition)
        throw std::runtime_error(description);
}

void check_c_sdk() {
    ooa_api_v1 api{};
    check(ooa_get_api(1, 1, sizeof(api), &api) == OOA_OK && api.abi_major == 1 &&
          api.abi_minor == 1 && api.frame_create && api.frame_signal && api.frame_release,
          "C ABI 1.1 bootstrap failed");
    float pcm = 0.375f;
    const ooa_plane_desc plane{sizeof(plane), 11, &pcm, 1};
    ooa_frame_desc frame_desc{};
    frame_desc.struct_size = sizeof(frame_desc);
    frame_desc.sample_rate = 48'000;
    frame_desc.sample_count = 1;
    frame_desc.planes = {&plane, 1, sizeof(plane)};
    ooa_frame* raw = nullptr;
    check(api.frame_create(&frame_desc, &raw) == OOA_OK && raw, "C SDK frame creation failed");
    const std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(raw, api.frame_release);
    pcm = 0.0f;
    ooa_signal_view signal{};
    signal.struct_size = sizeof(signal);
    check(api.frame_signal(frame.get(), 0, &signal) == OOA_OK && signal.signal_id == 11 &&
          signal.sample_count == 1 && signal.samples && signal.samples[0] == 0.375f,
          "C SDK frame source PCM failed");
}

void check_stock_adm() {
    std::istringstream xml{
        "<ebuCoreMain><coreMetadata><format><audioFormatExtended>"
        "<audioObject audioObjectID='AO_1001' audioObjectName='o'><gain>1.5tail</gain></audioObject>"
        "</audioFormatExtended></format></coreMetadata></ebuCoreMain>"};
    const auto document = adm::parseXml(xml);
    const auto object = document->lookup(adm::parseAudioObjectId("AO_1001"));
    // Stock libadm parses the numeric prefix. The ADM component rejects the
    // same malformed numeric value through its private typed parser.
    check(object && object->get<adm::Gain>().asLinear() == 1.5, "stock libadm parser behavior changed");
}

} // namespace

void check_coexistence() {
    check_c_sdk();
    check_stock_adm();
}
