// SPDX-License-Identifier: Apache-2.0
#pragma once

// The experimental C++ SDKs (OpenObjectAudioAdm, OpenObjectAudioIamf) export
// their API; the core and C shared library compile the same sources without it.
#if defined(OOA_ADM_CPP_BUILD) || defined(OOA_IAMF_CPP_BUILD)
#define OOA_CPP_SDK_BUILD
#elif defined(OOA_ADM_CPP_USE) || defined(OOA_IAMF_CPP_USE)
#define OOA_CPP_SDK_USE
#endif

#if defined(_WIN32) && defined(OOA_CPP_SDK_BUILD)
#define OOA_CPP_PUBLIC __declspec(dllexport)
#elif defined(_WIN32) && defined(OOA_CPP_SDK_USE)
#define OOA_CPP_PUBLIC __declspec(dllimport)
#elif (defined(OOA_CPP_SDK_BUILD) || defined(OOA_CPP_SDK_USE)) && (defined(__GNUC__) || defined(__clang__))
#define OOA_CPP_PUBLIC __attribute__((visibility("default")))
#else
#define OOA_CPP_PUBLIC
#endif
