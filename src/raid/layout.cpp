#include <tau/shora/raid/layout.hpp>
#include <algorithm>

namespace tau::shora {
void RaidConfig::validate() const {
    require((layout == Layout::stripe && members >= 1 && members <= 10) ||
            (layout == Layout::raid10 && members >= 4 && members <= 10 && members % 2 == 0) ||
            (layout == Layout::mirror && members == 2) ||
            (layout == Layout::raid5 && members >= 3 && members <= 10) ||
            (layout == Layout::raid6 && members >= 4 && members <= 10), Errc::invalid, "unsupported RAID geometry");
}
std::uint32_t RaidConfig::parity() const { return layout == Layout::stripe ? 0 : layout == Layout::raid6 ? 2 : 1; }
std::uint32_t RaidConfig::data_members() const { return layout == Layout::raid10 ? members / 2 : members - parity(); }
const char* RaidConfig::name() const {
    switch (layout) {
        case Layout::stripe: return members==1 ? "single" : "raid0";
        case Layout::mirror: return "mirror";
        case Layout::raid5: return "raid5";
        case Layout::raid6: return "raid6";
        case Layout::raid10: return "raid10";
    }
    throw Error(Errc::invalid,"unknown RAID layout");
}
namespace {
std::uint8_t mul(std::uint8_t a, std::uint8_t b) {
    std::uint8_t result = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1) result ^= a;
        bool carry = a & 128; a = static_cast<std::uint8_t>(a << 1);
        if (carry) a ^= 0x1d;
        b >>= 1;
    }
    return result;
}
void add_scaled(std::span<std::uint8_t> dest, const Bytes& src, std::uint8_t factor) {
    if (!factor) return;
    if (factor == 1) {
        for (std::size_t i = 0; i < src.size(); ++i) dest[i] ^= src[i];
    } else {
        for (std::size_t i = 0; i < src.size(); ++i) dest[i] ^= mul(factor, src[i]);
    }
}
std::uint8_t power(std::uint8_t a, unsigned n) {
    std::uint8_t r = 1; while (n) { if (n & 1) r = mul(r, a); a = mul(a, a); n >>= 1; } return r;
}
Bytes row(std::uint32_t member, std::uint32_t k) {
    Bytes r(k);
    if (member < k) r[member] = 1;
    else for (std::uint32_t j = 0; j < k; ++j) r[j] = member == k ? 1 : power(2, j);
    return r;
}
}
std::vector<Bytes> encode_shards(const RaidConfig& c, std::span<const std::uint8_t> payload) {
    c.validate(); auto k = c.data_members(); auto n = (payload.size() + k - 1) / k;
    std::vector<Bytes> out(c.members, Bytes(n));
    auto remaining = payload;
    for (std::uint32_t i = 0; i < k; ++i) {
        auto part = remaining.first(std::min(n, remaining.size()));
        std::copy(part.begin(), part.end(), out[i].begin());
        remaining = remaining.subspan(part.size());
    }
    if (c.layout == Layout::mirror || c.layout == Layout::raid10) {
        for (unsigned i=0;i<k;++i) out[i+k]=out[i];
        return out;
    }
    for (std::uint32_t m = k; m < c.members; ++m) {
        auto r = row(m, k);
        for (std::uint32_t j = 0; j < k; ++j) add_scaled(out[m], out[j], r[j]);
    }
    return out;
}
Bytes decode_shards(const RaidConfig& c, const std::vector<std::optional<Bytes>>& shards, std::size_t length) {
    c.validate(); require(shards.size() == c.members, Errc::invalid, "wrong shard count");
    require(length <= 1024 * 1024, Errc::corrupt, "snapshot too large");
    auto k = c.data_members(); auto n = (length + k - 1) / k;
    std::vector<std::uint32_t> available;
    for (std::uint32_t i = 0; i < c.members; ++i) if (shards[i]) {
        require(shards[i]->size() == n, Errc::corrupt, "wrong shard length"); available.push_back(i);
    }
    require(available.size() >= k, Errc::unavailable, "RAID failure budget exceeded");
    if (c.layout == Layout::raid10) {
        Bytes result;
        for (unsigned i=0;i<k;++i) {
            const auto& a=shards[i]; const auto& b=shards[i+k];
            require(a || b,Errc::unavailable,"both copies of a RAID10 stripe are missing");
            require(!a || !b || *a==*b,Errc::corrupt,"RAID10 copies disagree");
            const auto& bytes=a ? *a : *b;
            result.insert(result.end(),bytes.begin(),bytes.end());
        }
        result.resize(length);
        return result;
    }
    std::vector<Bytes> matrix(k, Bytes(k * 2));
    for (std::uint32_t i = 0; i < k; ++i) {
        auto r = c.layout == Layout::mirror ? Bytes{1} : row(available[i], k);
        std::copy(r.begin(), r.end(), matrix[i].begin()); matrix[i][k + i] = 1;
    }
    for (std::uint32_t col = 0; col < k; ++col) {
        auto pivot = col; while (pivot < k && !matrix[pivot][col]) ++pivot;
        require(pivot < k, Errc::corrupt, "singular recovery matrix"); std::swap(matrix[col], matrix[pivot]);
        auto inverse = power(matrix[col][col], 254);
        for (auto& v : matrix[col]) v = mul(v, inverse);
        for (std::uint32_t i = 0; i < k; ++i) if (i != col) {
            auto factor = matrix[i][col];
            for (std::uint32_t j = 0; j < 2 * k; ++j) matrix[i][j] ^= mul(factor, matrix[col][j]);
        }
    }
    Bytes payload(k * n);
    for (std::uint32_t i = 0; i < k; ++i)
        for (std::uint32_t j = 0; j < k; ++j)
            add_scaled(std::span(payload).subspan(i * n, n), *shards[available[j]], matrix[i][k + j]);
    payload.resize(length);
    auto expected = encode_shards(c, payload);
    for (auto i : available) require(expected[i] == *shards[i], Errc::corrupt, "inconsistent RAID shards");
    return payload;
}
}
