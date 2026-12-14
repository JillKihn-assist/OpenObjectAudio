// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/truehd_probe.hpp>

#include <cstdio>
#include <fstream>
#include <iostream>

// Both offline PCM tools consume the complete stream. A late decode, range
// or close failure invalidates even a previously written prefix.
template<class Transform>
int truehd_file(const char* source, const char* path, Transform transform) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        std::cerr << "Cannot read input\n";
        return 2;
    }
    auto* output = std::fopen(path, "wbx");
    if (!output) {
        std::cerr << "Cannot create output (expected a new file)\n";
        return 2;
    }
    const bool ok = transform(input, output);
    const bool closed = std::fclose(output) == 0;
    if (!closed) std::cerr << "PCM close error\n";
    if (ok && closed) return 0;
    std::remove(path);
    return 1;
}

template<class Worker, class Consume, class Failed>
bool truehd_blocks(std::istream& input, Worker& worker, Consume consume, Failed failed) {
    std::array<std::uint8_t, 16384> chunk;
    while (input.read(reinterpret_cast<char*>(chunk.data()), chunk.size()) || input.gcount()) {
        auto bytes = std::span(chunk).first(static_cast<std::size_t>(input.gcount()));
        while (!bytes.empty()) {
            const auto block = worker.push(bytes);
            if (block.status == ooa::TruehdStatus::error) return failed(block);
            bytes = bytes.subspan(block.consumed_bytes);
            if (block.status == ooa::TruehdStatus::need_input) break;
            if (!consume(block)) return false;
        }
    }
    if (input.bad()) {
        std::cerr << "FBA read error\n";
        return false;
    }
    const auto end = worker.finish();
    return end.status == ooa::TruehdStatus::end || failed(end);
}
