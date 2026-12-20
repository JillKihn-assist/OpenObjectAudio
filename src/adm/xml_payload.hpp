// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ooa::adm_detail {

// BS.2088-2 §§6–7. The limit covers the decoded BXML or SubXMLChunk text.
// Bw64Error offsets identify the first encoded byte in the source file.
std::string decode_xml_payload(std::string encoded, std::uint16_t format,
                               std::size_t limit, std::uint64_t offset);

} // namespace ooa::adm_detail
