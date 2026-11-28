// SPDX-License-Identifier: Apache-2.0
#pragma once

#if defined(_WIN32) && defined(OOA_ADM_CPP_BUILD)
#define OOA_CPP_PUBLIC __declspec(dllexport)
#elif defined(_WIN32) && defined(OOA_ADM_CPP_USE)
#define OOA_CPP_PUBLIC __declspec(dllimport)
#elif (defined(OOA_ADM_CPP_BUILD) || defined(OOA_ADM_CPP_USE)) && \
    (defined(__GNUC__) || defined(__clang__))
#define OOA_CPP_PUBLIC __attribute__((visibility("default")))
#else
#define OOA_CPP_PUBLIC
#endif
