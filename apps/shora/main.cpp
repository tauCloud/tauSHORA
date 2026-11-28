#include "commands.hpp"

#include <iostream>

namespace
{
void print_help()
{
    std::cout << "tauSHORA experimental storage laboratory\n"
                 "  cache-file-create PATH SLOTS  Create a new disposable 4096-byte-record cache file\n"
                 "  pool-block-create-paged ID BLOCKS GROUPS  Format with protected HDD paged mapping\n"
                 "  pool-block-create-packed ID BLOCKS GROUPS  Format with packed 4 KiB payloads and checkpointed "
                 "record headers\n"
                 "  pool-block-create-checkpointed ID BLOCKS GROUPS  Format with bounded block-log recovery\n"
                 "  pool-block-create ID BLOCKS GROUPS  Format a pool volume for 4096-byte translation\n"
                 "  pool-block-read ID LBA BLOCKS GROUPS\n"
                 "  pool-block-write ID LBA INPUT GROUPS\n"
                 "  pool-block-discard ID LBA BLOCKS GROUPS\n"
                 "  pool-block-inspect|pool-block-gc|pool-block-scrub ID GROUPS\n"
                 "  inventory                 Read-only sysfs inventory (JSON)\n"
                 "  admin SOCKET COMMAND ...  Manage an active pool export\n"
                 "  pool-balance-plan|pool-balance-status GROUPS\n"
                 "  pool-balance-start running|paused GROUPS  Opt into directory v2 and persistent balance\n"
                 "  pool-balance-step|pool-balance-resume|pool-balance-pause|pool-balance-cancel GROUPS\n"
                 "  report-device PATH        Read-only Linux zone report (JSON)\n"
                 "  demo mirror|raid5|raid6    In-memory durable recovery demo\n"
                 "  inspect IMAGE...          Read-only simulator image inspection\n"
                 "  file-create PATH          Create a new persistent laboratory member file\n"
                 "  file-array-create LAYOUT POOL FILE...  Initialize empty member files\n"
                 "  file-inspect FILE...      Read-only persistent array inspection\n"
                 "  file-volume-create ID zoned|conventional ZONES FILE...\n"
                 "  file-write ID LBA INPUT FILE...  Durably write INPUT bytes\n"
                 "  file-read ID LBA BLOCKS FILE...  Read blocks to binary stdout\n"
                 "  file-replace SLOT NEWFILE FILE...  Persist a replacement intent\n"
                 "  file-repair FILE...       Persist a same-roster repair intent\n"
                 "  file-step FILE...         Execute one bounded maintenance step\n"
                 "  file-resume FILE...       Finish a persisted maintenance job\n"
                 "  native-member-create PATH ZONE_MIB ZONES [METADATA_MIB]  Create a persistent zoned emulator\n"
                 "  linux-member-create --confirm-empty PATH  Label an empty whole Linux host-managed disk\n"
                 "  native-array-create LAYOUT POOL ZONES FILE...  Initialize native placement\n"
                 "  native-array-create-rotating raid5 POOL ZONES [--stripe-unit-kib N] FILE...  Rotate RAID5 data "
                 "and parity in a new paged array\n"
                 "  native-array-create-paged LAYOUT POOL ZONES [--stripe-unit-kib N] FILE...  Use HDD paged "
                 "checksum tables\n"
                 "  native-volume-create ID ZONES FILE...\n"
                 "  native-inspect FILE...    Inspect native volumes (JSON)\n"
                 "  pool-create NAME FILE...  Create protected pool catalog in one native group\n"
                 "  pool-add-group GROUPS --new FILE...  Add a whole native group\n"
                 "  pool-inspect GROUPS       Inspect pool; separate group file lists with --group\n"
                 "  pool-volume-create NAME ZONES GROUPS  Allocate whole zones across groups\n"
                 "  pool-volume-create-in NAME ZONES GROUP_ID GROUPS  Select protection policy\n"
                 "  pool-grow-volume NAME ZONES GROUPS  Append stable logical extents\n"
                 "  pool-read NAME LBA BLOCKS GROUPS | pool-write NAME LBA INPUT GROUPS\n"
                 "  pool-reset NAME ZONE GROUPS | pool-scrub GROUPS\n"
                 "  pool-move-start NAME ZONE TARGET_GROUP GROUPS  Begin cross-group migration\n"
                 "  pool-move-step|pool-move-resume|pool-move-pause|pool-move-cancel GROUPS\n"
                 "  native-write ID LBA INPUT FILE...\n"
                 "  native-read ID LBA BLOCKS FILE...\n"
                 "  native-reset ID ZONE FILE...\n"
                 "  native-grow-pool ZONES FILE...\n"
                 "  native-grow-volume ID ZONES FILE...\n"
                 "  native-scrub FILE...      Verify metadata, log replicas and all data shards\n"
                 "  native-job-start KIND FILE...  Begin persistent scrub or rebalance\n"
                 "  native-job-step FILE...   Advance maintenance through one logical zone\n"
                 "  native-job-pause FILE...  Persist a maintenance pause\n"
                 "  native-job-resume FILE... Finish native scrub/rebalance\n"
                 "  native-job-cancel FILE... Cancel remaining maintenance work\n"
                 "  native-replace SLOT NEWFILE FILE...  Enroll a native replacement (rebuild remains pending)\n"
                 "  native-step FILE...       Advance native rebuild to the next checkpoint\n"
                 "  native-resume FILE...     Finish native data and tail rebuild\n"
                 "  native-pause FILE...      Persist rebuild pause after metadata enrollment\n"
                 "  block-create-paged ID BLOCKS FILE...  Format with protected HDD paged mapping\n"
                 "  block-create-packed ID BLOCKS FILE...  Format with packed 4 KiB payloads and checkpointed record "
                 "headers\n"
                 "  block-create-checkpointed ID BLOCKS FILE...  Format with bounded block-log recovery\n"
                 "  block-create ID BLOCKS FILE...  Format an empty native volume for 4096-byte random I/O\n"
                 "  block-inspect ID FILE...\n"
                 "  block-write ID LBA INPUT FILE...\n"
                 "  block-read ID LBA BLOCKS FILE...\n"
                 "  block-discard ID LBA BLOCKS FILE...\n"
                 "  block-gc ID FILE...       Copy live records and reset one obsolete segment\n"
                 "  block-scrub ID FILE...\n"
                 "Native export uses the VM-only shora_ublk_lab companion. No physical disk initialization is "
                 "available.\n";
}

std::vector<tau::shora::cli::command> all_commands()
{
    std::vector<tau::shora::cli::command> commands;
    tau::shora::cli::add_device_commands(commands);
    tau::shora::cli::add_legacy_commands(commands);
    tau::shora::cli::add_array_commands(commands);
    tau::shora::cli::add_pool_commands(commands);
    tau::shora::cli::add_block_commands(commands);
    return commands;
}
} // namespace

int main(int argc, char** argv)
{
    using namespace tau::shora;
    try
    {
        const cli::invocation in{argc > 1 ? argv[1] : "help", argc, argv};
        if (in.command == "help" || in.command == "--help")
        {
            print_help();
            return 0;
        }
        for (const auto& command : all_commands())
        {
            if (command.accepts(in))
            {
                command.run(in);
                return 0;
            }
        }
        throw error(errc::invalid, "unknown command or arguments; use --help");
    }
    catch (const std::exception& e)
    {
        std::cerr << "shora: " << e.what() << '\n';
        return 1;
    }
}
