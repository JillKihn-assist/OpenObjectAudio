// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "../src/cli/truehd_input.hpp"

#include <cstdio>
#include <iostream>

template<class Transform>
int truehd_file(const char* source, const char* path, const TruehdRange& range, Transform transform) {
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
    bool ok = false;
    try {
        TruehdInput stream(input, source, range);
        ok = transform(stream, output);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
    }
    const bool closed = std::fclose(output) == 0;
    if (!closed) std::cerr << "PCM close error\n";
    if (ok && closed) return 0;
    std::remove(path);
    return 1;
}

template<class Worker, class Consume, class Failed>
bool truehd_blocks(TruehdInput& input, Worker& worker, Consume consume, Failed failed) {
    for (;;) {
        auto bytes = input.next();
        if (bytes.empty()) break;
        while (!bytes.empty()) {
            const auto block = worker.push(bytes);
            if (block.status == ooa::TruehdStatus::error) return failed(block);
            bytes = bytes.subspan(block.consumed_bytes);
            if (block.status == ooa::TruehdStatus::need_input) break;
            if (!consume(block)) return false;
        }
    }
    const auto end = worker.finish();
    return end.status == ooa::TruehdStatus::end || failed(end);
}
