#pragma once
// Assertion helpers shared by every test case.
#include <tau/shora/base/base.hpp>

#include <cstddef>
#include <stdexcept>

namespace tau::shora::test
{
inline std::size_t checks = 0;

inline void check(bool b, const char* message)
{
    ++checks;
    if (!b)
    {
        throw std::runtime_error(message);
    }
}

template <class F>
inline void rejects(F&& f)
{
    bool rejected = false;
    try
    {
        f();
    }
    catch (const error&)
    {
        rejected = true;
    }
    check(rejected, "operation should have failed");
}
} // namespace tau::shora::test
