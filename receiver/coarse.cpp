// SPDX-License-Identifier: Apache-2.0
#include "coarse.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#if defined(__ARM_FEATURE_SIMD32)
#include <arm_acle.h>
#endif

namespace eph::signal::coarse {
namespace {
constexpr int frac = 1 << 16;
constexpr int period = half_chips * frac;
constexpr double baseband_hz = raw_hz / 8;

// Four chronological ADC nibbles make one complete Fs/4 turn. The two
// signed sums plus a bias of 64 fit in separate bytes. Combining two
// complete turns sets each byte's high bit iff that axis is nonnegative.
struct RawSums { std::uint16_t lut[65536]; };
struct Pair { int i,q; };
constexpr RawSums raw_sums() {
    constexpr int level[]={1,3,-1,-3};
    Pair pair[256]{};
    for(unsigned b=0;b<256;++b)
        pair[b]={level[(b>>2)&3]+level[(b>>4)&3], level[b&3]-level[(b>>6)&3]};
    RawSums out{};
    for(unsigned k=0;k<65536;++k) {
        const auto a=pair[k&255], b=pair[k>>8];
        out.lut[k]=std::uint16_t(64+a.i-b.i + 256*(64+a.q-b.q));
    }
    return out;
}
// Pico SDK copies .time_critical into SRAM on flash boots. This table sees
// noise-driven indices, so XIP cache locality cannot bound its access time.
#if defined(__ARM_ARCH_8M_MAIN__)
__attribute__((section(".time_critical.eph_coarse_lut")))
#endif
constexpr auto sums=raw_sums();

template<unsigned phase>
void pack_epoch(const std::uint8_t* src, Epoch& out) {
    for(unsigned w=0;w<words_per_epoch;++w) {
        std::uint32_t i=0,q=0;
        const unsigned count=std::min(32u,half_chips-32*w);
        for(unsigned n=0;n<count;n+=8) {
            unsigned bits=0;
            const unsigned used=std::min(8u,count-n);
            for(unsigned k=0;k<used;++k,src+=4) {
                std::uint16_t a,b;
                std::memcpy(&a,src,2); std::memcpy(&b,src+2,2);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
                a=__builtin_bswap16(a); b=__builtin_bswap16(b);
#endif
                const unsigned xy=sums.lut[a]+sums.lut[b];
                unsigned negative;
                if constexpr (phase==0) negative=~xy;
                if constexpr (phase==1) negative=((~xy>>8)&255u)|((xy-0x0101u)<<8);
                if constexpr (phase==2) negative=xy-0x0101u;
                if constexpr (phase==3) negative=((xy-0x0101u)>>8)|(~xy<<8);
                bits=(bits>>1)|(negative&0x8080u);
            }
            // Eight iterations pack both axes into independent byte lanes.
            bits>>=8-used;
            i|=(bits&255u)<<n; q|=((bits>>8)&255u)<<n;
        }
        out.i[w]=i; out.q[w]=q;
    }
}
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
inline unsigned aligned_half_chip_sum(const std::uint8_t* src) {
    std::uint16_t first, second;
    std::memcpy(&first, src, sizeof(first));
    std::memcpy(&second, src + 2, sizeof(second));
    return sums.lut[first] + sums.lut[second];
}

template<unsigned count>
inline unsigned aligned_sign_bytes(const std::uint8_t* src) {
    static_assert(count == 8 || count == 6);
    unsigned bits = 0;
    for (unsigned k = 0; k < count; k += 2) {
        const unsigned first = aligned_half_chip_sum(src + 4*k);
        const unsigned second = aligned_half_chip_sum(src + 4*k + 4);
        // Bit 7 of each byte is set for a nonnegative sum. Insert two
        // half-chips together and complement after the complete byte.
        bits = (bits >> 2) | ((first >> 1) & 0x4040u) | (second & 0x8080u);
    }
    return (~bits >> (8 - count)) & (((1u << count) - 1) * 0x101u);
}

void pack_aligned(const std::uint8_t* src, Epoch& out, unsigned first, unsigned end) {
    static_assert(half_chips % 8 == 6);
    auto* i = reinterpret_cast<std::uint8_t*>(out.i.data());
    auto* q = reinterpret_cast<std::uint8_t*>(out.q.data());
    src += first * 32;
    for (unsigned k = first; k < std::min(end, half_chips / 8); ++k, src += 32) {
        const unsigned bits = aligned_sign_bytes<8>(src);
        i[k] = std::uint8_t(bits);
        q[k] = std::uint8_t(bits >> 8);
    }
    if (end <= half_chips / 8) return;
    // The last six half-chips share the last byte. Its high two bits stay zero.
    const unsigned bits = aligned_sign_bytes<6>(src);
    i[half_chips/8] = std::uint8_t(bits);
    q[half_chips/8] = std::uint8_t(bits >> 8);
}
#endif

// Only the intra-group carrier slope is quantized (1/1024 turn/sample).
// Re-evaluate each group origin from the 32-bit phase accumulator. The
// two masks implement a complex conjugate quarter-turn without a multiply.
constexpr int max_slope = 51;
struct Rotation { std::uint8_t swap, invert_i; };
constexpr auto rotations() {
    std::array<std::array<Rotation,64>,2*max_slope+1> table{};
    for (int slope=-max_slope; slope<=max_slope; ++slope) {
        for (int phase=0; phase<64; ++phase) {
            unsigned swap=0, inv=0;
            for (int k=0; k<8; ++k) {
                const unsigned angle = static_cast<unsigned>(phase*16+slope*k+128);
                const unsigned quadrant = (angle>>8)&3;
                swap |= (quadrant&1)<<k;
                inv |= (quadrant>>1)<<k;
            }
            table[slope+max_slope][phase] = {static_cast<std::uint8_t>(swap),
                                           static_cast<std::uint8_t>(inv)};
        }
    }
    return table;
}
constexpr auto rotation = rotations();

// Sample one sine/cosine cycle by complex recurrence at compile time. Linear
// interpolation across a 1/256-turn interval keeps amplitude error below 8e-5.
constexpr auto oscillator_table() {
    std::array<IQf,257> table{};
    double c=1,s=0;
    constexpr double dc=.9996988186962042201, ds=.024541228522912288;
    for(unsigned n=0;n<256;++n) {
        table[n]={float(c),float(s)};
        const double next=c*dc-s*ds;
        s=s*dc+c*ds; c=next;
    }
    table[256]=table[0];
    return table;
}
constexpr auto oscillator=oscillator_table();
IQf phasor(std::uint32_t phase) {
    const unsigned j=phase>>24;
    const float f=float((phase>>8)&65535u)*(1.f/65536);
    const auto a=oscillator[j], b=oscillator[j+1];
    return {a.i+f*(b.i-a.i), a.q+f*(b.q-a.q)};
}

inline int add_ones(unsigned bits, int total) {
#if defined(__ARM_FEATURE_SIMD32)
    bits -= (bits >> 1) & 0x55555555u;
    bits = (bits & 0x33333333u) + ((bits >> 2) & 0x33333333u);
    const unsigned counts = (bits + (bits >> 4)) & 0x0f0f0f0fu;
    // Each byte contains 0..8. Sum across lanes directly into the counter.
    return static_cast<int>(__usada8(counts, 0, static_cast<unsigned>(total)));
#else
    return total + __builtin_popcount(bits);
#endif
}
struct Counts { int i{}, q{}; };
[[gnu::always_inline]] inline void add_mismatches(Counts& sum, std::uint32_t i, std::uint32_t q,
                           std::uint32_t replica, std::uint32_t valid) {
    sum.i = add_ones((i^replica)&valid, sum.i);
    sum.q = add_ones((q^replica)&valid, sum.q);
}
IQf signed_sum(Counts n,unsigned count) {
    return {float(int(count)-2*n.i), float(int(count)-2*n.q)};
}
}

Replica ca_replica(const Code& code) {
    Replica out;
    for (unsigned n=0; n<32*out.words.size(); ++n)
        out.words[n/32] |= std::uint32_t(code[(n%half_chips)/2]<0)<<(n%32);
    return out;
}

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
void preprocess_half(const std::uint8_t* bytes, Epoch& out, bool second) {
    static_assert(words_per_epoch % 2 == 0);
    constexpr unsigned half = 2 * words_per_epoch;
    pack_aligned(bytes, out, second ? half : 0, second ? 2*half : half);
}
#endif

bool preprocess(const PackedBlock& block, Epoch& out) {
    if (!block.bytes || block.size!=bytes_per_ms) return false;
    out.first_sample=block.first_sample;
    out.discontinuity=block.discontinuity;
    switch (block.first_sample&3) {
        case 0:
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            pack_aligned(block.bytes, out, 0, words_per_epoch*4);
#else
            pack_epoch<0>(block.bytes,out);
#endif
            break;
        case 1: pack_epoch<1>(block.bytes,out); break;
        case 2: pack_epoch<2>(block.bytes,out); break;
        default: pack_epoch<3>(block.bytes,out); break;
    }
    return true;
}

template<bool smooth_carrier>
static Sums interval(const Epoch& epoch, const Replica& code, unsigned first, unsigned count,
                    double cp, double chips_per_half, double fd, double turns) {
    if (!count || first>=half_chips || count>half_chips-first ||
        !std::isfinite(cp) || !std::isfinite(turns) || !std::isfinite(fd) ||
        std::abs(fd)>101000 || !(chips_per_half>=.49 && chips_per_half<=.51))
        return {};
    const unsigned skip=first%32, end=first+count;
    constexpr double one_turn = 4294967296.;
    const double input_turns=std::abs(turns)<=1.1 ? turns : std::remainder(turns,1.);
    const double carrier=input_turns-fd*skip/baseband_hz;
    const auto first_phase=static_cast<std::uint32_t>(std::llround(input_turns*one_turn));
    auto phase = static_cast<std::uint32_t>(std::llround(carrier*one_turn)) + (1u<<25);
    const auto step = static_cast<std::uint32_t>(std::llround(8*fd/baseband_hz*one_turn));
    const auto half_step=static_cast<std::uint32_t>(std::llround(fd*(one_turn/(2*baseband_hz))));
    const auto& rotate = rotation[max_slope + int(std::lround(fd/baseband_hz*1024))];

    // Track the first late half-chip index in Q16.16. Dither the aperture
    // within each half chip; early and late use exactly the same choice.
    const double input_code=std::abs(cp)<=2.*code_length ? cp : std::remainder(cp,double(code_length));
    const double phase0 = (input_code-skip*chips_per_half)*2
                        + 15.5*(2*chips_per_half-1) - 1.5;
    int index = static_cast<int>(std::llround(phase0*frac))%period;
    if (index<0) index+=period;
    const int advance = static_cast<int>(std::lround(32*frac*(2*chips_per_half)));
    auto dither=(std::uint32_t(epoch.first_sample/8)+first/32)*0x9e3779b9u;
    Counts e{}, p{}, l{};
    Sums output{};
    // Accumulate integer E/P/L across complete words until 1/32 turn
    // elapses. With <= 31.25 Hz over 1 ms, one rotation covers the epoch.
    unsigned bucket_start=first, bucket_words=words_per_epoch, close_word=0;
    if constexpr (smooth_carrier) {
        if (std::abs(fd)>baseband_hz/(32.*count)) {
            const auto n=static_cast<unsigned>(baseband_hz/(32.*std::abs(fd)))+1;
            bucket_words=std::max(1u,n/32);
        }
        close_word=first/32+bucket_words;
    }
    for (unsigned w=first/32; 32*w<end; ++w) {
        unsigned bit=unsigned(index + int(dither>>16))>>16;
        if (bit>=half_chips) bit-=half_chips;
        dither+=0x9e3779b9u;
        index+=advance;
        if (index>=period) index-=period;
        // Align the middle replica. Its first bit is one half-chip
        // ahead of late, so the shift count is always in [0,31].
        const auto* ca = code.words.data() + bit/32;
        const unsigned shift = bit%32;
        const auto low = ca[0] >> shift;
        const auto high = ca[1] << (31 - shift);
        const auto late = low | (high << 1);
        const auto prompt = (low >> 1) | high;
        const auto tail = shift == 31 ? ca[2] : (ca[1] >> (shift + 1));
        const auto early = (prompt >> 1) | (tail << 31);
        const auto lo=w==first/32 ? skip : 0;
        const auto hi=std::min(32u,end-32*w);
        const auto valid=(~0u<<lo)&(~0u>>(32-hi));
        if constexpr (smooth_carrier) {
            const auto i=epoch.i[w], q=epoch.q[w];
            add_mismatches(e,i,q,early,valid);
            add_mismatches(p,i,q,prompt,valid);
            add_mismatches(l,i,q,late,valid);
            const unsigned stop=32*w+hi;
            if (w+1==close_word || stop==end) {
                const unsigned n=stop-bucket_start;
                const unsigned half_samples=(bucket_start-first)+(stop-first)-1;
                const auto lo=phasor(first_phase+half_step*half_samples);
                auto rotate_sum=[&](IQf& out,Counts v) __attribute__((always_inline)) {
                    const auto x=signed_sum(v,n);
                    out.i+=lo.i*x.i+lo.q*x.q; out.q+=lo.i*x.q-lo.q*x.i;
                };
                rotate_sum(output.early,e); rotate_sum(output.prompt,p); rotate_sum(output.late,l);
                e={}; p={}; l={}; bucket_start=stop; close_word+=bucket_words;
            }
            continue;
        }
        std::uint32_t swap=0, inv=0;
        for (unsigned k=0; k<32; k+=8) {
            const Rotation r=rotate[phase>>26];
            phase+=step;
            swap |= std::uint32_t(r.swap)<<k;
            inv |= std::uint32_t(r.invert_i)<<k;
        }
        const auto select = (epoch.i[w]^epoch.q[w])&swap;
        const auto i=(epoch.i[w]^select)^inv;
        const auto q=(epoch.q[w]^select)^(inv^swap);
        add_mismatches(l,i,q,late,valid);
        add_mismatches(p,i,q,prompt,valid);
        add_mismatches(e,i,q,early,valid);
    }
    if constexpr (smooth_carrier) return output;
    return {signed_sum(e,count),signed_sum(p,count),signed_sum(l,count)};
}

Sums track_interval(const Epoch& epoch,const Replica& code,unsigned first,unsigned count,
                    double cp,double chips_per_half,double fd,double turns) {
    if (std::abs(fd)<=2000.)
        return interval<true>(epoch,code,first,count,cp,chips_per_half,fd,turns);
    return interval<false>(epoch,code,first,count,cp,chips_per_half,fd,turns);
}

Sums correlate(const Epoch& epoch,const Replica& code,double cp,double fd,double turns) {
    const double rate=.5*(1+fd/l1_hz);
    return interval<false>(epoch,code,0,half_chips,cp+3.5*rate/8,rate,fd,turns+3.5*fd/raw_hz);
}
}
