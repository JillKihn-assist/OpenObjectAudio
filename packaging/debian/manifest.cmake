# SPDX-License-Identifier: Apache-2.0
set(manifest "debian/libooa-dev/usr/share/OpenObjectAudio/licenses/manifest.json")
file(SHA256 "debian/libooa0/usr/lib/${multiarch}/libooa.so.0" sha)
file(READ "${manifest}" contents)
string(JSON contents SET "${contents}" OpenObjectAudio sha256 "\"${sha}\"")
file(WRITE "${manifest}" "${contents}\n")
