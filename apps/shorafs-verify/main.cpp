#include <tau/shora/device/file_zoned.hpp>
#include <tau/shora/device/linux_zoned.hpp>
#include <tau/shora/fs/shora_fs.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <iostream>
#include <memory>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/evp.h>

namespace
{
using namespace tau::shora;
constexpr std::size_t page = 4096;
using hash = std::array<std::uint8_t, 32>;
using bytes = std::span<const std::uint8_t>;

class sha256
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_{EVP_MD_CTX_new(), EVP_MD_CTX_free};

public:
    void begin()
    {
        require(
            context_ && EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) == 1,
            errc::io,
            "SHA-256 initialization failed"
        );
    }

    void add(bytes value)
    {
        require(EVP_DigestUpdate(context_.get(), value.data(), value.size()) == 1, errc::io, "SHA-256 update failed");
    }

    hash finish()
    {
        hash digest{};
        unsigned length = 0;
        require(
            EVP_DigestFinal_ex(context_.get(), digest.data(), &length) == 1 && length == digest.size(),
            errc::io,
            "SHA-256 finalization failed"
        );
        return digest;
    }
};

// A two-level digest, independent of physical layout and extent boundaries.
// Each logical page has exactly one slot. Absent slots denote sparse holes.
class file_hash
{
    std::vector<hash> leaves_;
    std::vector<std::uint64_t> seen_;
    sha256 digest_;
    const std::array<std::uint8_t, page> zero_{};

    hash leaf(bytes data, std::size_t length)
    {
        digest_.begin();
        digest_.add(data);
        if (data.size() < length)
        {
            digest_.add(bytes(zero_).first(length - data.size()));
        }
        return digest_.finish();
    }

public:
    const std::uint64_t size;

    explicit file_hash(std::uint64_t n)
        : size(n)
    {
        require(n <= 32ULL * 1024 * 1024 * 1024, errc::bounds, "file exceeds 32 GiB verification limit");
        leaves_.resize((n + page - 1) / page);
        seen_.resize((leaves_.size() + 63) / 64);
    }

    void add(std::uint64_t offset, bytes data)
    {
        require(
            offset % page == 0 && offset <= size && data.size() <= size - offset,
            errc::corrupt,
            "invalid logical file range"
        );
        while (!data.empty())
        {
            const auto i = offset / page;
            const auto n = std::min(page, data.size());
            auto& word = seen_.at(i / 64);
            const auto bit = std::uint64_t{1} << (i % 64);
            require(!(word & bit), errc::corrupt, "duplicate file page");
            word |= bit;
            leaves_.at(i) = leaf(data.first(n), std::min<std::uint64_t>(size - offset, page));
            offset += n;
            data = data.subspan(n);
        }
    }

    std::pair<std::string, std::string> finish()
    {
        const auto empty = leaf(zero_, page);
        for (std::size_t i = 0; i < leaves_.size(); ++i)
        {
            if (!(seen_[i / 64] & (std::uint64_t{1} << (i % 64))))
            {
                const auto remaining = size - i * page;
                leaves_[i] = remaining < page ? leaf({}, remaining) : empty;
            }
        }
        digest_.begin();
        constexpr std::string_view domain = "shoraFS-4K-v1\n";
        digest_.add({reinterpret_cast<const std::uint8_t*>(domain.data()), domain.size()});
        encoder length;
        length.u64(size);
        digest_.add(length.bytes);
        if (!leaves_.empty())
        {
            static_assert(sizeof(hash) == 32);
            digest_.add({reinterpret_cast<const std::uint8_t*>(leaves_.data()), leaves_.size() * sizeof(hash)});
        }
        const auto whole = digest_.finish();
        digest_.begin();
        constexpr std::string_view sample_domain = "shoraFS-sample-v1\n";
        digest_.add({reinterpret_cast<const std::uint8_t*>(sample_domain.data()), sample_domain.size()});
        digest_.add(length.bytes);
        // The sample includes both ends. Keep repeated indices for short
        // files, and don't read any extra data from the original volume.
        if (!leaves_.empty())
        {
            for (std::uint64_t i = 0; i < 256; ++i)
            {
                digest_.add(leaves_[i * (leaves_.size() - 1) / 255]);
            }
        }
        return {hex(whole), hex(digest_.finish())};
    }

private:
    static std::string hex(const hash& value)
    {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string out;
        for (auto b : value)
        {
            out.push_back(digits[b >> 4]);
            out.push_back(digits[b & 15]);
        }
        return out;
    }
};

void plain(const char* path, std::optional<file_hash>& hash)
{
    const int fd = ::open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    require(fd >= 0, errc::io, "cannot open plain input");

    struct close_fd
    {
        explicit close_fd(int descriptor)
            : fd(descriptor)
        {
        }

        close_fd(const close_fd&) = delete;
        close_fd& operator=(const close_fd&) = delete;
        close_fd(close_fd&&) = delete;
        close_fd& operator=(close_fd&&) = delete;
        int fd;

        ~close_fd()
        {
            ::close(fd);
        }
    } guard{fd};

    struct stat initial{};

    struct stat after{};

    require(
        !fstat(fd, &initial) && S_ISREG(initial.st_mode) && initial.st_size >= 0,
        errc::invalid,
        "plain input must be a regular file"
    );
    hash.emplace(initial.st_size);
    byte_buffer block(1_MiB);
    for (std::uint64_t offset = 0; offset < hash->size;)
    {
        const auto count = std::min(block.size(), hash->size - offset);
        std::size_t filled = 0;
        while (filled < count)
        {
            const auto n = ::read(fd, block.data() + filled, count - filled);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            require(n > 0, errc::io, "short plain input read");
            filled += n;
        }
        hash->add(offset, bytes(block).first(count));
        offset += count;
    }
    require(
        !fstat(fd, &after) && initial.st_size == after.st_size && initial.st_ctim.tv_sec == after.st_ctim.tv_sec
            && initial.st_ctim.tv_nsec == after.st_ctim.tv_nsec,
        errc::io,
        "plain input changed during verification"
    );
}
} // namespace

int main(int argc, char** argv)
{
    using namespace tau::shora;
    try
    {
        int i = 1;
        bool physical = false;
        std::optional<std::size_t> cache_pages;
        std::optional<std::string> expected;
        while (i < argc)
        {
            const std::string_view arg = argv[i];
            if (arg == "--linux" && !physical)
            {
                physical = true;
                ++i;
            }
            else if (arg == "--index-cache-pages" && i + 1 < argc && !cache_pages)
            {
                const std::string_view value = argv[i + 1];
                std::size_t n = 0;
                const auto* const end = argv[i + 1] + value.size();
                const auto parsed = std::from_chars(argv[i + 1], end, n);
                require(
                    parsed.ec == std::errc{} && parsed.ptr == end && n && n <= paged_index::max_array_cache_pages,
                    errc::invalid,
                    "invalid --index-cache-pages (expected 1..65536)"
                );
                cache_pages = n;
                i += 2;
            }
            else if (arg == "--expect" && i + 1 < argc && !expected)
            {
                expected = argv[i + 1];
                i += 2;
                require(
                    expected->size() == 64 && expected->find_first_not_of("0123456789abcdef") == std::string::npos,
                    errc::invalid,
                    "expected 64 lowercase hexadecimal characters"
                );
            }
            else
            {
                break;
            }
        }
        using clock = std::chrono::steady_clock;
        const auto start = clock::now();
        auto elapsed = [&]
        { return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count(); };
        std::int64_t assembly_ms = 0;
        std::int64_t metadata_ms = 0;
        std::int64_t payload_ms = 0;
        std::uint64_t recovery_pages = 0;
        std::uint64_t extra_pages = 0;
        std::uint64_t used_pages = 0;
        std::optional<file_hash> digest;
        shora_fs::verification stats;
        if (argc - i == 2 && std::string_view(argv[i]) == "plain" && !physical && !cache_pages)
        {
            plain(argv[i + 1], digest);
        }
        else if (argc - i >= 4 && std::string_view(argv[i]) == "volume")
        {
            const std::vector<std::string> paths(argv + i + 3, argv + argc);
            zoned_file_set members;
            if (physical)
            {
                for (const auto& path : paths)
                {
                    auto device = linux_zoned_device::open(path, false);
                    members.metadata.push_back(device->metadata());
                    members.data.push_back(std::move(device));
                }
            }
            else
            {
                members = open_zoned_files(paths, false);
            }
            const std::string index = std::string("fs/") + argv[i + 1];
            array_options options;
            if (cache_pages)
            {
                options.index_cache_id = index;
                options.index_cache_pages = *cache_pages;
            }
            cache_pages = options.index_cache_pages;
            stripe_array reader(checkpoint_store::assemble(members.metadata, false), members.data, options);
            assembly_ms = elapsed();
            const auto recovered = reader.index_stats(index);
            recovery_pages = recovered.reads;
            used_pages = recovered.used_pages;
            stats = shora_fs::verify_file(
                reader,
                argv[i + 1],
                argv[i + 2],
                {[&](const shora_fs::file& f)
                 {
                     metadata_ms = elapsed() - assembly_ms;
                     extra_pages = reader.index_stats(index).reads - recovery_pages;
                     digest.emplace(f.size);
                 },
                 [&](std::uint64_t offset, bytes data)
                 { require_value(digest, errc::corrupt, "missing verification header").add(offset, data); }}
            );
            payload_ms = elapsed() - assembly_ms - metadata_ms;
        }
        else
        {
            std::cerr
                << "usage: shorafs_verify [--expect HEX] plain FILE\n"
                   "       shorafs_verify [--expect HEX] [--linux] [--index-cache-pages N] volume ID /PATH MEMBER...\n";
            return 2;
        }
        auto& computed = require_value(digest, errc::corrupt, "missing verification header");
        const auto [actual, sample] = computed.finish();
        const bool mismatch = expected && actual != *expected;
        std::cout << "algorithm=shoraFS-4K-v1 sha256_tree=" << actual << " sample_sha256=" << sample
                  << " bytes=" << computed.size << " transaction=" << stats.transaction << " extents=" << stats.extents
                  << " segments=" << stats.segments << " plan_bytes=" << stats.plan_bytes
                  << " windows=" << stats.windows << " live_bytes=" << stats.live_bytes
                  << " read_bytes=" << stats.read_bytes << " logical_jumps=" << stats.logical_jumps
                  << " ordered_jumps=" << stats.ordered_jumps << " index_cache_pages=" << cache_pages.value_or(0)
                  << " index_used_pages=" << used_pages << " index_recovery_reads=" << recovery_pages
                  << " index_check_reads=" << extra_pages << " assembly_ms=" << assembly_ms
                  << " metadata_ms=" << metadata_ms << " payload_ms=" << payload_ms << " elapsed_ms=" << elapsed()
                  << " result="
                  << (mismatch   ? "mismatch"
                      : expected ? "match"
                                 : "computed")
                  << '\n';
        return mismatch ? 1 : 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "verification failed: " << e.what() << '\n';
        return 2;
    }
}
