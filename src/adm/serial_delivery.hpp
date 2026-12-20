// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/adm_serial.hpp>

namespace ooa::adm_detail {
// A host that cannot allocate its views can retry the undelivered PCM
// with a different block size. Reading PCM only advances the sample cursor.
struct SerialDelivery {
    static void undo(AdmSerialReader& reader, const SceneFrame& frame) noexcept;
};
} // namespace ooa::adm_detail
