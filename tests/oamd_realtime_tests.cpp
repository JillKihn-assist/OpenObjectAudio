// SPDX-License-Identifier: Apache-2.0
// OamdRenderer::prepare and OamdRenderPlan::execute against process(): the same
// samples, bit for bit, whatever order and thread the plans run in, and no
// allocation while a plan executes.
#include <ooa/oamd_renderer.hpp>
#include "fixtures/oamd_render_period.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
thread_local bool counting{};
thread_local std::size_t allocations{};

void* allocate(std::size_t size) {
    if (counting) ++allocations;
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return allocate(size);
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return ::operator new(size, tag); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
using namespace ooa;
using Error = OamdRenderError;
using Layout = OamdLayout;
using Frames = std::vector<std::shared_ptr<const JocBoundFrame>>;
using Planes = std::vector<std::vector<float>>;
using ooa::test::Stream;

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) throw std::runtime_error(std::to_string(__LINE__) + " " #x);                               \
    } while (false)

OamdFrame decode(std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i < hex.size(); i += 2)
        bytes.push_back(static_cast<std::uint8_t>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16)));
    OamdDecoder decoder;
    auto result = decoder.decode({bytes, 0, bytes.size() * 8});
    CHECK(result.error == OamdError::none);
    return std::move(result.frame);
}

constexpr auto centre_bed = "0011008628000c01e0b020b010708c0e1181c23038460708c0e1181c23038460708c014000";
constexpr auto bed_9_1_6 = "1e197fc436000221084210842108421084200100";
constexpr auto lfe_rows = "05847000051d25290b00810b70580400";

std::vector<OamdUpdate>& updates(OamdFrame& native) {
    for (auto& element : native.elements)
        if (auto* objects = std::get_if<OamdObjects>(&element.data)) return objects->updates;
    throw std::runtime_error("no object element");
}

struct Gain {
    unsigned offset, duration;
    double db;
};

// The packet's first update repeated at each offset, every slot at the gain.
OamdFrame timed(std::string_view hex, const std::vector<Gain>& gains) {
    auto native = decode(hex);
    auto& list = updates(native);
    const auto model = list.front();
    list.clear();
    for (const auto& g : gains) {
        auto u = model;
        u.start_sample = g.offset;
        u.ramp_samples = g.duration;
        for (auto& object : u.objects) {
            object.active = true;
            object.gain_db.value = g.db;
        }
        list.push_back(std::move(u));
    }
    return native;
}

std::unique_ptr<OamdRenderer> renderer(Layout preset, OamdColdStart cold) {
    auto setup = OamdRenderer::create({make_oamd_layout(preset), 48000, 7, {}, cold});
    CHECK(setup.error == Error::none && setup.renderer);
    return std::move(setup.renderer);
}

// Two packets of the given gains, sliced at random lengths through the tail.
Frames slices(const OamdFrame& first, const OamdFrame& second, unsigned seed) {
    Stream stream;
    std::mt19937 random(seed);
    Frames frames;
    auto take = [&](unsigned count) {
        while (count) {
            const unsigned chunk = std::min(count, seed ? 1 + static_cast<unsigned>(random() % 400) : count);
            frames.push_back(stream.take(chunk));
            count -= chunk;
        }
    };
    stream.submit(first, 0, 0);
    take(1536);
    stream.submit(second, 1536, 1);
    take(1536);
    stream.binding.finish();
    stream.signal.finish();
    take(1152);
    return frames;
}

std::vector<RenderedAudio> processed(Layout preset, OamdColdStart cold, const Frames& frames) {
    const auto r = renderer(preset, cold);
    std::vector<RenderedAudio> out;
    for (const auto& frame : frames) {
        auto result = r->process(*frame);
        CHECK(result.error == Error::none && result.audio);
        out.push_back(std::move(*result.audio));
    }
    return out;
}

// Executes plan into planes, counting allocations on this thread.
std::size_t execute(const OamdRenderPlan& plan, Planes& planes, Error expected = Error::none) {
    std::vector<float*> pointers;
    for (auto& p : planes) pointers.push_back(p.data());
    allocations = 0;
    counting = true;
    const auto error = plan.execute(pointers);
    counting = false;
    CHECK(error == expected);
    return allocations;
}

Planes storage(const OamdRenderPlan& plan, float fill = 0) {
    return Planes(plan.channels(), std::vector<float>(plan.info().sample_count, fill));
}

bool same_bits(std::span<const float> a, std::span<const float> b) {
    return std::ranges::equal(std::as_bytes(a), std::as_bytes(b));
}

void same(const OamdRenderPlan& plan, const Planes& planes, const RenderedAudio& reference) {
    const auto info = plan.info();
    CHECK(info.epoch == reference.info.epoch && info.sample_rate == reference.info.sample_rate &&
          info.start_sample == reference.info.start_sample && info.sample_count == reference.info.sample_count);
    CHECK(plan.channels() == reference.layout.size());
    CHECK(std::ranges::equal(planes, reference.planes, same_bits));
}

// Every frame prepared before any plan runs, then the plans executed last to
// first on another thread, and one reused plan prepared and executed in turn.
void equivalent(Layout preset, OamdColdStart cold, const Frames& frames) {
    const auto reference = processed(preset, cold, frames);
    const auto ahead = renderer(preset, cold);
    std::vector<OamdRenderPlan> plans(frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto result = ahead->prepare(*frames[i], plans[i]);
        CHECK(result.error == Error::none && !result.audio);
    }
    std::vector<Planes> outputs;
    for (const auto& plan : plans) outputs.push_back(storage(plan, 1));
    std::size_t counted{};
    std::thread audio([&] {
        for (std::size_t i = plans.size(); i--;) counted += execute(plans[i], outputs[i]);
    });
    audio.join();
    CHECK(counted == 0);
    for (std::size_t i = 0; i < plans.size(); ++i) same(plans[i], outputs[i], reference[i]);

    const auto serial = renderer(preset, cold);
    OamdRenderPlan plan;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        CHECK(serial->prepare(*frames[i], plan).error == Error::none);
        auto planes = storage(plan);
        CHECK(execute(plan, planes) == 0);
        same(plan, planes, reference[i]);
    }
}

void ramps() {
    // Ramps that start, cross a packet and a slice boundary, and are interrupted.
    const auto first = timed(centre_bed, {{0, 127, 0}, {33, 63, -12}, {89, 0, -6}, {321, 1536, 0}});
    const auto second = timed(centre_bed, {{0, 2048, -3}, {1065, 512, 0}});
    for (unsigned seed : {0u, 1u, 2u}) {
        const auto frames = slices(first, second, seed);
        for (auto cold : {OamdColdStart::silence_until_first_update, OamdColdStart::first_target}) {
            equivalent(Layout::surround_5_1, cold, frames);
            equivalent(Layout::surround_7_1_4, cold, frames);
        }
    }
    // The same 16 input slots drive each room, with two ramps per packet.
    const auto bed_first = timed(bed_9_1_6, {{0, 767, -6}, {768, 767, 0}});
    const auto bed_second = timed(bed_9_1_6, {{0, 767, -9}, {768, 767, -3}});
    for (const auto room : {Layout::surround_7_1_6, Layout::surround_9_1_4, Layout::surround_9_1_6})
        equivalent(room, OamdColdStart::silence_until_first_update, slices(bed_first, bed_second, 3));
    // An LFE plane beside two JOC rows.
    const auto lfe_first = timed(lfe_rows, {{0, 255, 0}});
    const auto lfe_second = timed(lfe_rows, {{100, 511, -6}});
    equivalent(Layout::surround_5_1, OamdColdStart::first_target, slices(lfe_first, lfe_second, 4));
}

// Compare reused callback storage with a continuous whole-packet render.
// 480 leaves 96 samples before the first boundary. Larger periods span two
// or more packets, and the slice count changes as the start offset advances.
void callback_periods() {
    constexpr auto layout = Layout::surround_9_1_6;
    constexpr auto cold = OamdColdStart::first_target;
    constexpr auto packet_samples = JocSignalDecoder::frame_samples;
    constexpr unsigned periods = 6;
    constexpr unsigned sizes[]{480, 1535, 1537, 2048, 8192};
    const auto packet = [](unsigned index) {
        return timed(bed_9_1_6, {{0, 767, -double(index % 7)}, {768, 767, -double((index + 3) % 7)}});
    };

    Stream stream;
    const auto whole = renderer(layout, cold);
    Planes reference(make_oamd_layout(layout).size());
    for (unsigned i = 0; i * packet_samples < periods * std::ranges::max(sizes); ++i) {
        stream.submit(packet(i), i * packet_samples, i);
        const auto result = whole->process(*stream.take(packet_samples));
        CHECK(result.audio);
        for (std::size_t ch = 0; ch < reference.size(); ++ch) {
            const auto& plane = result.audio->planes[ch];
            reference[ch].insert(reference[ch].end(), plane.begin(), plane.end());
        }
    }

    for (auto samples : sizes) {
        const auto sliced = renderer(layout, cold);
        test::PeriodSource source;
        test::PreparedPeriod period;
        Planes output(reference.size(), std::vector<float>(samples));
        std::vector<float*> pointers;
        for (auto& plane : output) pointers.push_back(plane.data());
        for (unsigned n = 0; n < periods; ++n) {
            source.read(period, samples, pointers, packet);
            CHECK(period.prepare(*sliced) == Error::none);
            for (auto& plane : output) std::ranges::fill(plane, 1.f);
            allocations = 0;
            counting = true;
            const auto error = period.execute();
            counting = false;
            CHECK(error == Error::none && allocations == 0);
            for (std::size_t ch = 0; ch < reference.size(); ++ch)
                CHECK(same_bits(output[ch], std::span(reference[ch]).subspan(n * samples, samples)));
        }
    }
}

void cold_slice() {
    // A plan of a slice that starts inside a running ramp carries its phase.
    Stream stream;
    stream.submit(timed(centre_bed, {{0, 256, 0}, {32, 255, -6}}));
    stream.take(577 + 65);
    const auto later = stream.take(128);
    CHECK(later->current && later->updates.empty());
    for (auto cold : {OamdColdStart::silence_until_first_update, OamdColdStart::first_target})
        equivalent(Layout::surround_5_1, cold, {later});
}

void errors() {
    Stream stream;
    stream.submit(timed(centre_bed, {{0, 127, 0}, {700, 63, -12}}));
    const auto a = stream.take(700), b = stream.take(600), c = stream.take(200);
    const auto reference = processed(Layout::surround_5_1, OamdColdStart::silence_until_first_update, {a, b, c});

    // Plans that were never prepared, or moved from, write nothing.
    OamdRenderPlan empty;
    CHECK(empty.channels() == 0 && empty.info().sample_count == 0);
    Planes sentinel(6, std::vector<float>(700, 5));
    const auto untouched = sentinel;
    CHECK(execute(empty, sentinel, Error::invalid_bound_frame) == 0 && sentinel == untouched);

    const auto r = renderer(Layout::surround_5_1, OamdColdStart::silence_until_first_update);
    OamdRenderPlan plan;
    CHECK(r->prepare(*a, plan).error == Error::none);
    // Another plane count or a missing plane is refused before any write.
    Planes five(5, std::vector<float>(700, 5)), six = sentinel;
    const auto five_untouched = five;
    CHECK(execute(plan, five, Error::invalid_bound_frame) == 0 && five == five_untouched);
    std::vector<float*> pointers;
    for (auto& p : six) pointers.push_back(p.data());
    pointers[3] = nullptr;
    CHECK(plan.execute(pointers) == Error::invalid_bound_frame && six == untouched);
    auto moved = std::move(plan);
    CHECK(plan.channels() == 0 && moved.channels() == 6);
    auto planes = storage(moved);
    CHECK(execute(moved, planes) == 0);
    same(moved, planes, reference[0]);

    // A failed prepare clears the plan and leaves the renderer where it was.
    CHECK(r->prepare(*c, moved).error == Error::discontinuity);
    CHECK(moved.channels() == 0 && moved.info().sample_count == 0);
    CHECK(execute(moved, sentinel, Error::invalid_bound_frame) == 0 && sentinel == untouched);
    auto overflow = *b;
    CHECK(!overflow.updates.empty());
    auto source = std::make_shared<JocBindingMetadata>(*overflow.updates.back().source);
    auto& event = overflow.updates.back();
    auto& object = std::get<OamdObjects>(source->native.elements[event.element_index].data)
                       .updates[event.update_index]
                       .objects[0];
    object.gain_db.value = 9000;
    object.active = true;
    event.source = std::move(source);
    CHECK(r->prepare(overflow, moved).error == Error::numeric_overflow && moved.channels() == 0);
    for (std::size_t i : {1u, 2u}) {
        CHECK(r->prepare(*(i == 1 ? b : c), moved).error == Error::none);
        planes = storage(moved);
        CHECK(execute(moved, planes) == 0);
        same(moved, planes, reference[i]);
    }
    r->drain();
    CHECK(r->prepare(*c, moved).error == Error::drained && moved.channels() == 0);
}
} // namespace

int main() {
    try {
        ramps();
        callback_periods();
        cold_slice();
        errors();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
