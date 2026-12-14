// SPDX-License-Identifier: Apache-2.0
// Link the C boundary statically so this executable can observe the last
// release without installing a callback or allocator in the public ABI.
#include <ooa/ooa.h>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <new>
#include <thread>

namespace {
static_assert(OOA_ABI_MAJOR == 1 && OOA_ABI_MINOR == 5);
thread_local const void* watched_frame{};

void check(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "C frame lifetime check failed at line %d\n", line);
        std::abort();
    }
}
#define CHECK(c) check((c), __LINE__)

ooa_frame* make_frame(const ooa_api_v1& api) {
    const uint64_t id = 53;
    const float samples[]{0.25f, -0.5f};
    ooa_plane_desc plane{sizeof(plane), id, samples, 1};
    ooa_speaker speaker{sizeof(speaker), OOA_FRONT_LEFT};
    ooa_element_desc bed{sizeof(bed), OOA_DIRECT_SPEAKERS, 7, &id, 1, {&speaker, 1, sizeof(speaker)}};
    ooa_frame_desc desc{sizeof(desc)};
    desc.sample_rate = 48000;
    desc.sample_count = 2;
    desc.planes = {&plane, 1, sizeof(plane)};
    desc.elements = {&bed, 1, sizeof(bed)};
    ooa_frame* frame{};
    CHECK(api.frame_create(&desc, &frame) == OOA_OK && frame);
    return frame;
}
} // namespace

void* operator new(std::size_t size) {
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if (p == watched_frame) watched_frame = nullptr;
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }

int main() {
    ooa_api_v1 api{};
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    auto* frame = make_frame(api);
    api.frame_retain(frame); // Each reader owns one reference.
    std::barrier start{2};
    std::latch reader_done{1};
    const auto read = [&] {
        start.arrive_and_wait();
        for (int n = 0; n < 256; ++n) {
            api.frame_retain(frame);
            ooa_signal_view pcm{sizeof(pcm)};
            ooa_element_view bed{sizeof(bed)};
            CHECK(api.frame_signal(frame, 0, &pcm) == OOA_OK && pcm.sample_count == 2);
            CHECK(api.frame_element(frame, 0, &bed) == OOA_OK && bed.signal_count == 1);
            api.frame_release(frame);
            CHECK(bed.signal_ids[0] == 53 && pcm.signal_id == 53);
            CHECK(pcm.samples[0] == 0.25f && pcm.samples[pcm.sample_stride] == -0.5f);
        }
    };
    std::thread worker([&] {
        read();
        reader_done.wait();
        ooa_frame_info info{sizeof(info)};
        CHECK(api.frame_info(frame, &info) == OOA_OK && info.sample_rate == 48000);
        watched_frame = frame;
        api.frame_release(frame);
        CHECK(watched_frame == nullptr);
    });
    read();
    api.frame_release(frame);
    reader_done.count_down();
    worker.join();
}
