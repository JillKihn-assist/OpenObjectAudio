# SPDX-License-Identifier: Apache-2.0
set(manifest "debian/libooa-dev/usr/share/OpenObjectAudio/licenses/manifest.json")
file(READ "${manifest}" contents)
file(SHA256 "debian/libooa0/usr/lib/${multiarch}/libooa.so.0" sha)
string(JSON contents SET "${contents}" OpenObjectAudio sha256 "\"${sha}\"")
string(JSON io GET "${contents}" OpenObjectAudioIO file)
file(SHA256 "debian/libooa-io0/usr/lib/${multiarch}/${io}" sha)
string(JSON contents SET "${contents}" OpenObjectAudioIO sha256 "\"${sha}\"")
file(WRITE "${manifest}" "${contents}\n")
