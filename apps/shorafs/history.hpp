#pragma once
#include <tau/shora/fs/control.hpp>
#include <tau/shora/fs/shora_fs.hpp>

namespace tau::shora::cli
{
class fs_admin;

bool changes_history(fs_history_control::operation action);

// One report can span several ioctls. A competing large report
// invalidates the cursor. Never repeat a mutation to fetch more output.
class history_control
{
    std::string report_;
    std::size_t sent_ = 0;
    std::uint64_t token_ = 0;

public:
    void execute(shora_fs& fs, fs_admin* admin, fs_history_control& message);
};

int history_client(int argc, char** argv);
} // namespace tau::shora::cli
