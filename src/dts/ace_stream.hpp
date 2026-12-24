// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "ace_bits.hpp"
#include <array>
#include <span>
#include <ooa_dts_ace.hpp>

namespace ooa::dts::ace {
using Plane = std::array<float, 1024>;
template<class T> using Bands = std::array<T,22>;
enum class Prediction { uniform11, unary21 };
enum class LtsFlag { reuse, change };
enum class Masking { peak, envelope };
enum class Refinement { per_band, per_bin, per_bin_tail };
enum class Partition { joint, component, centered, slot };

struct DecodeOptions {
    Prediction prediction{Prediction::uniform11};
    Refinement refinement{Refinement::per_band};
    Partition partition{Partition::joint};
    LtsFlag lts_flag{LtsFlag::reuse};
    Masking masking{Masking::peak};
};

struct Stream {
    unsigned rate{48000}, channels{1}, effective_bands{22};
    bool predictive{}, deemphasis{};
    DecodeOptions options{};
    unsigned coding_mode{}, first{}, active{1}, coded_bands{};
    bool short_frame{}, highres{}, shf{}, thf{};
    unsigned lag{}, conditioning{};
    std::array<float,3> coefficients{};
    // Table 10-6 row in use (-1 without LTS) and the raw coefficient flag
    // of a differential lag (-1 when the stream read no such flag).
    int lts_filter{-1}, lts_bit{-1};
    Bands<unsigned> blocks{}, stereo{}, lr_mode{};
    unsigned ms_mono{}, model{}, parameter{10};
    Bands<int> alloc{}, alloc_min{}, alloc_max{}, refinement{}, saved{};
    int unallocated{};
    std::array<Bands<double>,2> lognorm{}, with_offset{};
    std::array<Plane,2> spectra{};
    std::uint32_t seed{0x92D68CA2u};
    Partition direct_partition() const noexcept {
        return options.partition == Partition::centered || options.partition == Partition::slot
            ? Partition::component : options.partition;
    }
    float random() noexcept {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return static_cast<float>(seed >> 8) * 0x1p-24f;
    }
};

// Captured only while tracing. Prediction history stores the refined levels.
struct StreamTrace {
    std::array<Bands<double>, 2> initial_lognorm{};
    Bands<int> estimated{};
    int intercept{-1}; // Q10, or -1 when no curve was searched.
    std::array<unsigned, 5> marks{};
    std::array<unsigned, 2> lts_marks{}; // Start and end of Table 9-41.
    unsigned payload{};                   // Stream payload length in bits.
    bool spare_nonzero{};                 // A one bit after late refinement.
};

// Stream header, band allocation, shape reconstruction and level refinement.
void decode_stream(Bits&, Stream&, const Stream* previous, StreamTrace* trace = nullptr);
void read_allocation(Bits&, Stream&, const Stream* previous, StreamTrace* trace = nullptr);
void read_bands(Bits&, Stream&);
void normalize(std::span<float> values, float gain);
unsigned region(unsigned band);

struct Split {
    unsigned bits1, bits2;
    float norm1, norm2;
    bool final;
};
Split partition(Bits&, unsigned budget, unsigned n, double log_size, Partition);
void read_vector(Bits&, Stream&, unsigned band, unsigned budget, unsigned remaining,
                 unsigned blocks, float gain, std::span<float> out);
void reshape(std::span<float> vector, unsigned band_start, unsigned old_blocks, unsigned new_blocks);
struct Synthesis {
    std::array<Plane,2> pending{}, history{};
    std::array<float,2> feedback{};
    bool primed{}, short_frame{}, deemphasis{};
    unsigned lag{}, old_lag{};
    std::array<float,3> coefficients{}, old_coefficients{};
};
bool synthesize(Stream&, Synthesis&, std::span<Plane> out);
} // namespace ooa::dts::ace
