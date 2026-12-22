#pragma once
#include <tau/shora/io/engine.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <iostream>

namespace tau::shora::lab
{
// Only data devices are registered, in argument order. A slot stays
// anonymous in the output. Metadata queues and synchronous I/O are excluded.
class member_metrics final : public io::ring_observer
{
    struct histogram
    {
        // Eight subdivisions per power of two, starting at 8 ns.
        std::array<std::atomic<std::uint64_t>, 512> bins{};
    };

    struct member
    {
        const storage_device* device = nullptr;
        std::array<histogram, 3> hist{};
    };

    std::vector<std::unique_ptr<member>> members_;

public:
    void add(const storage_device* device)
    {
        members_.push_back(std::make_unique<member>());
        members_.back()->device = device;
    }

    void sample(const storage_device& device, io::opcode op, std::uint64_t ns) noexcept override
    {
        for (const auto& m : members_)
        {
            if (m->device == &device)
            {
                const auto shift = std::bit_width(ns | 8ULL) - 4;
                const auto bin = shift * 8ULL + (ns >> shift);
                auto& h = m->hist[op == io::opcode::read ? 0 : op == io::opcode::write ? 1 : 2];
                h.bins[bin].fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    void print() const
    {
        constexpr std::array names{"read", "write", "flush"};
        for (std::size_t i = 0; i < members_.size(); ++i)
        {
            for (unsigned op = 0; op < names.size(); ++op)
            {
                std::cout << "member_latency slot=" << i << " op=" << names[op];
                const auto& bins = members_[i]->hist[op].bins;
                for (std::size_t b = 0; b < bins.size(); ++b)
                {
                    if (auto n = bins[b].load())
                    {
                        const auto high = b < 8 ? b : ((std::uint64_t{9} + b % 8) << (b / 8 - 1)) - 1;
                        std::cout << " " << high << "=" << n;
                    }
                }
                std::cout << '\n';
            }
        }
    }
};
} // namespace tau::shora::lab
