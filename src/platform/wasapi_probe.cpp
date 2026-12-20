// SPDX-License-Identifier: Apache-2.0
#include "wasapi_probe.hpp"

#include <windows.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>

#include <cstring>
#include <iostream>
#include <memory>

namespace ooa::wasapi {
namespace {

template<class T>
struct Interface {
    T* ptr{};
    Interface() = default;
    Interface(const Interface&) = delete;
    Interface& operator=(const Interface&) = delete;
    ~Interface() { if (ptr) ptr->Release(); }
};

struct Property {
    PROPVARIANT value{};
    ~Property() { PropVariantClear(&value); }
};

void hex(std::ostream& out, std::uint32_t value, unsigned digits) {
    while (digits) out.put("0123456789ABCDEF"[(value >> (4 * --digits)) & 15]);
}

// Escaping UTF-16 code units keeps JSON independent of the console code page.
void write_string(const wchar_t* s) {
    if (!s) {
        std::cout << "null";
        return;
    }
    std::cout.put('"');
    while (*s) {
        unsigned c = *s++;
        if (c >= 0x20 && c < 0x7f) {
            if (c == '"' || c == '\\') std::cout.put('\\');
            std::cout.put(static_cast<char>(c));
            continue;
        }
        if (c >= 0xd800 && c <= 0xdfff) {
            if (c <= 0xdbff && *s >= 0xdc00 && *s <= 0xdfff) {
                std::cout << "\\u";
                hex(std::cout, c, 4);
                c = *s++;
            } else {
                c = 0xfffd;
            }
        }
        std::cout << "\\u";
        hex(std::cout, c, 4);
    }
    std::cout.put('"');
}

bool endpoint(IMMDeviceCollection& devices, UINT index, const WAVEFORMATEX& format) {
    Interface<IMMDevice> device;
    Interface<IAudioClient> client;
    const char* step = "Item";
    HRESULT hr = devices.Item(index, &device.ptr);
    LPWSTR raw_id{};
    if (SUCCEEDED(hr)) {
        step = "GetId";
        hr = device.ptr->GetId(&raw_id);
    }
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(raw_id, CoTaskMemFree);
    Property name, form;
    bool has_name = false, has_form = false;
    if (SUCCEEDED(hr)) {
        Interface<IPropertyStore> properties;
        if (SUCCEEDED(device.ptr->OpenPropertyStore(STGM_READ, &properties.ptr))) {
            has_name = SUCCEEDED(properties.ptr->GetValue(PKEY_Device_FriendlyName, &name.value))
                    && name.value.vt == VT_LPWSTR;
            has_form = SUCCEEDED(properties.ptr->GetValue(PKEY_AudioEndpoint_FormFactor, &form.value))
                    && form.value.vt == VT_UI4;
        }
        step = "Activate";
        hr = device.ptr->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                  reinterpret_cast<void**>(&client.ptr));
    }
    if (SUCCEEDED(hr)) {
        step = "IsFormatSupported";
        hr = client.ptr->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &format, nullptr);
        if (hr == S_OK || hr == AUDCLNT_E_UNSUPPORTED_FORMAT) step = nullptr;
    }
    // GetDevicePeriod is legal before Initialize. It gives the exclusive
    // minimum, not the actual buffer size negotiated by a playback host.
    REFERENCE_TIME minimum{};
    const bool supported = !step && hr == S_OK;
    const auto timing = supported ? client.ptr->GetDevicePeriod(nullptr, &minimum) : S_OK;

    std::cout << R"({"index":)" << index << R"(,"endpoint_id":)";
    write_string(id.get());
    std::cout << R"(,"friendly_name":)";
    write_string(has_name ? name.value.pwszVal : nullptr);
    // EndpointFormFactor 9 includes both HDMI and DisplayPort.
    std::cout << R"(,"form_factor":)";
    if (has_form) std::cout << form.value.ulVal;
    else std::cout << "null";
    std::cout << R"(,"is_format_supported":)" << (step ? "null" : hr == S_OK ? "true" : "false")
              << R"(,"hresult":"0x)";
    hex(std::cout, static_cast<std::uint32_t>(hr), 8);
    std::cout << '"';
    if (step) std::cout << R"(,"error_at":")" << step << '"';
    std::cout << R"(,"minimum_period_100ns":)";
    if (supported && timing == S_OK) std::cout << minimum;
    else std::cout << "null";
    if (timing != S_OK) {
        std::cout << R"(,"period_hresult":"0x)";
        hex(std::cout, static_cast<std::uint32_t>(timing), 8);
        std::cout << '"';
    }
    std::cout << '}';
    return !step && timing == S_OK;
}

int failure(const char* step, HRESULT hr) {
    std::cout << "[]";
    std::cerr << step << " failed: 0x";
    hex(std::cerr, static_cast<std::uint32_t>(hr), 8);
    std::cerr << '\n';
    return 1;
}
} // namespace

int report_endpoints(std::span<const std::uint8_t, 52> descriptor) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) return failure("CoInitializeEx", hr);
    struct Apartment {
        ~Apartment() { CoUninitialize(); }
    } apartment;

    Interface<IMMDeviceEnumerator> enumerator;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator.ptr));
    if (FAILED(hr)) return failure("CoCreateInstance", hr);
    Interface<IMMDeviceCollection> devices;
    hr = enumerator.ptr->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices.ptr);
    if (FAILED(hr)) return failure("EnumAudioEndpoints", hr);
    UINT count{};
    hr = devices.ptr->GetCount(&count);
    if (FAILED(hr)) return failure("GetCount", hr);

    WAVEFORMATEXTENSIBLE_IEC61937 format{};
    static_assert(sizeof(format) == descriptor.extent);
    std::memcpy(&format, descriptor.data(), sizeof(format));
    std::cout << '[';
    bool complete = true;
    for (UINT i = 0; i < count; ++i) {
        if (i) std::cout << ',';
        if (!endpoint(*devices.ptr, i, format.FormatExt.Format)) complete = false;
    }
    std::cout << ']';
    return complete && std::cout ? 0 : 1;
}
} // namespace ooa::wasapi
