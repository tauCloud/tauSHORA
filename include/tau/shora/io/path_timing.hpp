#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace tau::shora::io
{
// Optional wall time on the calling thread. A nested phase suspends its
// parent. This avoids adding a CLOSE or a checkpoint to the wait that
// triggered it. Work on a different thread has its own scope, if any.
struct path_timing
{
    enum class phase : unsigned
    {
        publish,
        read,
        submit,
        progress,
        install,
        close,
        durable,
        checkpoint
    };
    static constexpr std::array<std::string_view, 8>
        names{"publish", "read", "submit", "progress", "install", "close", "durable", "checkpoint"};
    std::array<std::uint64_t, names.size()> ns{};

    void add(const path_timing& sample) noexcept
    {
        for (std::size_t i = 0; i < ns.size(); ++i)
        {
            ns[i] += sample.ns[i];
        }
    }

private:
    using clock = std::chrono::steady_clock;
    inline static thread_local path_timing* current = nullptr;
    inline static thread_local std::uint64_t* bucket = nullptr;
    inline static thread_local clock::rep since = 0;

    static void change(std::uint64_t* next) noexcept
    {
        const auto now = clock::now().time_since_epoch().count();
        if (bucket)
        {
            const auto elapsed = clock::duration(now - since);
            *bucket += std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
        }
        bucket = next;
        since = now;
    }

public:
    class capture
    {
        path_timing* previous_ = current;
        std::uint64_t* parent_ = bucket;

    public:
        explicit capture(path_timing& data) noexcept
        {
            if (parent_)
            {
                change(nullptr);
            }
            current = &data;
        }

        capture(const capture&) = delete;
        capture& operator=(const capture&) = delete;

        ~capture()
        {
            current = previous_;
            if (parent_)
            {
                change(parent_);
            }
        }
    };

    class scope
    {
        std::uint64_t* parent_ = nullptr;

    public:
        explicit scope(phase part) noexcept
        {
            if (current)
            {
                parent_ = bucket;
                change(&current->ns[static_cast<unsigned>(part)]);
            }
        }

        scope(const scope&) = delete;
        scope& operator=(const scope&) = delete;

        ~scope()
        {
            if (current)
            {
                change(parent_);
            }
        }
    };
};
} // namespace tau::shora::io
