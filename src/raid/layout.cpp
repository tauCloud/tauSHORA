#include <tau/shora/raid/layout.hpp>

#include <algorithm>
#include <array>

namespace tau::shora
{
void raid_config::validate() const
{
    require(
        (layout == raid_layout::stripe && members >= 1 && members <= 10)
            || (layout == raid_layout::raid10 && members >= 4 && members <= 10 && members % 2 == 0)
            || (layout == raid_layout::mirror && members == 2)
            || (layout == raid_layout::raid5 && members >= 3 && members <= 10)
            || (layout == raid_layout::raid6 && members >= 4 && members <= 10),
        errc::invalid,
        "unsupported RAID geometry"
    );
}

std::uint32_t raid_config::parity() const
{
    return layout == raid_layout::stripe ? 0 : layout == raid_layout::raid6 ? 2 : 1;
}

std::uint32_t raid_config::data_members() const
{
    return layout == raid_layout::raid10 ? members / 2 : members - parity();
}

const char* raid_config::name() const
{
    switch (layout)
    {
        case raid_layout::stripe:
            return members == 1 ? "single" : "raid0";
        case raid_layout::mirror:
            return "mirror";
        case raid_layout::raid5:
            return "raid5";
        case raid_layout::raid6:
            return "raid6";
        case raid_layout::raid10:
            return "raid10";
    }
    throw error(errc::invalid, "unknown RAID layout");
}

namespace
{
// GF(2^8) with the polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11d) and the generator 2, as in Linux RAID6.
// exp holds two periods so that exp[log a + log b] needs no reduction.
struct gf_tables
{
    std::array<std::uint8_t, 510> exp{};
    std::array<std::uint8_t, 256> log{};
};

constexpr gf_tables make_gf_tables()
{
    gf_tables t;
    unsigned x = 1;
    for (unsigned i = 0; i < 255; ++i)
    {
        t.exp[i] = t.exp[i + 255] = static_cast<std::uint8_t>(x);
        t.log[x] = static_cast<std::uint8_t>(i);
        x <<= 1;
        if (x & 0x100)
        {
            x ^= 0x11d;
        }
    }
    return t;
}

constexpr gf_tables gf = make_gf_tables();

std::uint8_t inverse(std::uint8_t a)
{
    return gf.exp[255 - gf.log[a]];
}

// The generator row of member `member` among k data members: unit rows for data, ones for P, 2^j for Q.
byte_buffer row(std::uint32_t member, std::uint32_t k)
{
    byte_buffer r(k);
    if (member < k)
    {
        r[member] = 1;
    }
    else
    {
        for (std::uint32_t j = 0; j < k; ++j)
        {
            r[j] = member == k ? 1 : gf.exp[j];
        }
    }
    return r;
}

// P and Q (when `count` is 2) of the k data shards in `shards`, written to shards[k] and shards[k + 1].
template <typename Shards>
void encode_parity_shards(Shards& shards, std::uint32_t k, std::uint32_t count)
{
    std::array<std::span<const std::uint8_t>, 10> data{};
    for (std::uint32_t j = 0; j < k; ++j)
    {
        data.at(j) = shards[j];
    }
    gf_parity(
        std::span(data).first(k),
        shards[k],
        count == 2 ? std::span<std::uint8_t>(shards[k + 1]) : std::span<std::uint8_t>{}
    );
}
} // namespace

std::uint8_t gf_mul(std::uint8_t a, std::uint8_t b)
{
    return a && b ? gf.exp[gf.log[a] + gf.log[b]] : 0;
}

void gf_add_scaled(std::span<std::uint8_t> dest, std::span<const std::uint8_t> src, std::uint8_t factor)
{
    require(dest.size() >= src.size(), errc::invalid, "GF destination shorter than its source");
    if (factor == 1)
    {
        for (std::size_t i = 0; i < src.size(); ++i)
        {
            dest[i] ^= src[i];
        }
    }
    else if (factor)
    {
        std::array<std::uint8_t, 256> product{};
        for (unsigned x = 1; x < 256; ++x)
        {
            product.at(x) = gf.exp[gf.log[factor] + gf.log[x]];
        }
        for (std::size_t i = 0; i < src.size(); ++i)
        {
            dest[i] ^= product[src[i]];
        }
    }
}

void gf_parity(
    std::span<const std::span<const std::uint8_t>> data,
    std::span<std::uint8_t> p,
    std::span<std::uint8_t> q
)
{
    const auto n = p.size();
    require(!data.empty() && (q.empty() || q.size() == n), errc::invalid, "invalid parity shards");
    for (const auto& d : data)
    {
        require(d.size() == n, errc::invalid, "parity input shards differ in length");
    }
    // Horner's rule from the last shard: q = 2 q + d_j leaves q = sum of 2^j d_j. Both loops are plain
    // byte loops that compilers vectorize; 2 v is a shift and a conditional 0x1d per byte.
    const auto last = data.back();
    std::copy(last.begin(), last.end(), p.begin());
    if (!q.empty())
    {
        std::copy(last.begin(), last.end(), q.begin());
    }
    for (auto j = data.size() - 1; j-- > 0;)
    {
        const auto d = data[j];
        if (q.empty())
        {
            for (std::size_t i = 0; i < n; ++i)
            {
                p[i] ^= d[i];
            }
            continue;
        }
        for (std::size_t i = 0; i < n; ++i)
        {
            const auto v = q[i];
            p[i] ^= d[i];
            q[i] = static_cast<std::uint8_t>((v << 1) ^ ((v >> 7) * 0x1d) ^ d[i]);
        }
    }
}

std::vector<byte_buffer> encode_shards(const raid_config& c, std::span<const std::uint8_t> payload)
{
    c.validate();
    auto k = c.data_members();
    auto n = (payload.size() + k - 1) / k;
    std::vector<byte_buffer> out(c.members, byte_buffer(n));
    auto remaining = payload;
    for (std::uint32_t i = 0; i < k; ++i)
    {
        auto part = remaining.first(std::min(n, remaining.size()));
        std::copy(part.begin(), part.end(), out[i].begin());
        remaining = remaining.subspan(part.size());
    }
    if (c.layout == raid_layout::mirror || c.layout == raid_layout::raid10)
    {
        for (unsigned i = 0; i < k; ++i)
        {
            out[i + k] = out[i];
        }
        return out;
    }
    if (c.parity())
    {
        encode_parity_shards(out, k, c.parity());
    }
    return out;
}

byte_buffer decode_shards(
    const raid_config& c,
    const std::vector<std::optional<byte_buffer>>& shards,
    std::size_t length
)
{
    c.validate();
    require(shards.size() == c.members, errc::invalid, "wrong shard count");
    require(length <= 1_MiB, errc::corrupt, "snapshot too large");
    auto k = c.data_members();
    auto n = (length + k - 1) / k;
    std::vector<std::uint32_t> available;
    for (std::uint32_t i = 0; i < c.members; ++i)
    {
        if (const auto& shard = shards[i])
        {
            require(shard->size() == n, errc::corrupt, "wrong shard length");
            available.push_back(i);
        }
    }
    require(available.size() >= k, errc::unavailable, "RAID failure budget exceeded");
    if (c.layout == raid_layout::raid10)
    {
        byte_buffer result;
        for (unsigned i = 0; i < k; ++i)
        {
            const auto& a = shards[i];
            const auto& b = shards[i + k];
            require(!a || !b || *a == *b, errc::corrupt, "RAID10 copies disagree");
            const auto& bytes =
                a ? *a : require_value(b, errc::unavailable, "both copies of a RAID10 stripe are missing");
            result.insert(result.end(), bytes.begin(), bytes.end());
        }
        result.resize(length);
        return result;
    }
    // Reconstruct from the first k available shards. Every data shard present is among them, so the
    // shards left over are parity.
    byte_buffer payload(k * n);
    auto part = [&](std::uint32_t i) { return std::span(payload).subspan(i * n, n); };
    auto shard = [&](std::uint32_t i) -> const byte_buffer&
    { return require_value(shards[i], errc::corrupt, "missing available RAID shard"); };
    if (available[k - 1] == k - 1)
    {
        for (std::uint32_t i = 0; i < k; ++i)
        {
            std::ranges::copy(shard(i), part(i).begin());
        }
    }
    else
    {
        std::vector<byte_buffer> matrix(k, byte_buffer(static_cast<std::size_t>(k) * 2));
        for (std::uint32_t i = 0; i < k; ++i)
        {
            auto r = c.layout == raid_layout::mirror ? byte_buffer{1} : row(available[i], k);
            std::copy(r.begin(), r.end(), matrix[i].begin());
            matrix[i][k + i] = 1;
        }
        for (std::uint32_t col = 0; col < k; ++col)
        {
            auto pivot = col;
            while (pivot < k && !matrix[pivot][col])
            {
                ++pivot;
            }
            require(pivot < k, errc::corrupt, "singular recovery matrix");
            std::swap(matrix[col], matrix[pivot]);
            auto scale = inverse(matrix[col][col]);
            for (auto& v : matrix[col])
            {
                v = gf_mul(v, scale);
            }
            for (std::uint32_t i = 0; i < k; ++i)
            {
                if (i != col)
                {
                    auto factor = matrix[i][col];
                    for (std::uint32_t j = 0; j < 2 * k; ++j)
                    {
                        matrix[i][j] ^= gf_mul(factor, matrix[col][j]);
                    }
                }
            }
        }
        for (std::uint32_t i = 0; i < k; ++i)
        {
            for (std::uint32_t j = 0; j < k; ++j)
            {
                gf_add_scaled(part(i), shard(available[j]), matrix[i][k + j]);
            }
        }
    }
    // The consistency check equals re-encoding the payload and comparing every available shard: the k
    // shards used are reproduced exactly when the padding past `length` is zero (their rows are
    // invertible), so only the padding and the leftover parity shards need checking.
    require(
        std::all_of(payload.begin() + static_cast<std::ptrdiff_t>(length), payload.end(), [](auto b) { return !b; }),
        errc::corrupt,
        "inconsistent RAID shards"
    );
    if (available.size() > k)
    {
        std::vector<std::span<std::uint8_t>> parts(c.members);
        std::array<byte_buffer, 2> parity{byte_buffer(n), byte_buffer(n)};
        for (std::uint32_t i = 0; i < c.members; ++i)
        {
            parts[i] = i < k ? part(i) : std::span(parity.at(i - k));
        }
        encode_parity_shards(parts, k, c.parity());
        for (auto i : std::span(available).subspan(k))
        {
            require(std::ranges::equal(parts[i], shard(i)), errc::corrupt, "inconsistent RAID shards");
        }
    }
    payload.resize(length);
    return payload;
}
} // namespace tau::shora
