#include "commands.hpp"

#include <iostream>

namespace
{
void print_help()
{
    std::cout
        << "tauSHORA experimental storage laboratory\n"
           "  cache-file-plan SLOTS         Report cache payload, media and file sizes without creating a file\n"
           "  cache-file-create PATH SLOTS  Create a new disposable cache file with 4096-byte payloads\n"
           "  pool-block-create-packed ID BLOCKS GROUPS  Format with packed 4 KiB payloads and checkpointed "
           "record headers\n"
           "  pool-block-create ID BLOCKS GROUPS  Format a pool volume for 4096-byte translation\n"
           "  pool-block-read ID LBA BLOCKS GROUPS\n"
           "  pool-block-write ID LBA INPUT GROUPS\n"
           "  pool-block-discard ID LBA BLOCKS GROUPS\n"
           "  pool-block-inspect|pool-block-gc|pool-block-scrub ID GROUPS\n"
           "  fs admin SOCKET status|sync|scrub|scrub-report|pause|resume|cancel|replace SLOT PATH|grow OPTIONS\n"
           "  fs admin SOCKET clear-failing SLOT  Re-enable read repair after checking a member\n"
           "  fs admin SOCKET scrub-repair KIB_PER_SEC  Repair sealed bands at a per-member rate\n"
           "  fs admin SOCKET requests [begin]   Inspect a live request timing window or start a new one\n"
           "  fs admin SOCKET member-io          Read per-device operation times on Linux\n"
           "  fs admin SOCKET stripe-reads       Read RAID cache, prefetch and recovery counters\n"
           "  fs log-create [--preallocate|--block] PATH BYTES   Initialize a blank log\n"
           "  fs log-bind ID [--log-block 512|4096] (FILE FILE | --single FILE) MEMBERS...   Offline bind\n"
           "  fs log-detach ID [--profile] (FILE FILE | --single FILE) MEMBERS...   Offline detach after drain\n"
           "  fs log-repair ID (FILE FILE | --single FILE) MEMBERS...   Repair native media offline while bound\n"
           "  fs media [--repair] MEMBERS...   Check or repair native replicas and data shards offline\n"
           "  fs list ID MEMBERS...   List Format 3 metadata with bounded namespace memory (JSON Lines)\n"
           "  fs read ID INO OFFSET BYTES MEMBERS...   Read an exact Format 3 range to standard output\n"
           "  fs status ID MEMBERS...   Inspect a shoraFS volume offline (JSON)\n"
           "  fs grow ID [--zones N] [--metadata-pages N] [--apply] MEMBERS...   Preview or commit absolute targets\n"
           "  fs fsck ID [--repair] MEMBERS...   Check offline, optionally repair derived metadata\n"
           "  inventory                 Read-only sysfs inventory (JSON)\n"
           "  admin SOCKET COMMAND ...  Manage an active pool export\n"
           "  pool-balance-plan|pool-balance-status GROUPS\n"
           "  pool-balance-start running|paused GROUPS  Begin a persistent capacity-weighted balance\n"
           "  pool-balance-step|pool-balance-resume|pool-balance-pause|pool-balance-cancel GROUPS\n"
           "  report-device PATH        Read-only Linux zone report (JSON)\n"
           "  demo mirror|raid5|raid6    In-memory durable recovery demo\n"
           "  native-member-create PATH ZONE_MIB ZONES [METADATA_MIB [SECTOR_BYTES]]  Create a zoned emulator\n"
           "  linux-member-create --confirm-empty PATH  Label an empty whole Linux host-managed disk\n"
           "  native-array-create LAYOUT POOL ZONES [--format 8|9] [--stripe-unit-kib N] "
           "[--checksum-dirty-pages N] FILE...\n"
           "  native-array-create-rotating raid5 POOL ZONES [--format 8|9] [--stripe-unit-kib N] "
           "[--checksum-dirty-pages N] FILE...\n"
           "  native-migrate-v9 DEST_DIR SOURCE_FILE...  Copy a v8 file array into a new v9 directory\n"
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
           "  native-write ID LBA INPUT [--stripe-stage NEW_FILE BYTES] FILE...\n"
           "  native-read ID LBA BLOCKS FILE...\n"
           "  native-reset ID ZONE FILE...\n"
           "  native-grow-pool ZONES FILE...\n"
           "  native-grow-volume ID ZONES FILE...\n"
           "  native-scrub FILE...      Verify metadata, log replicas and all data shards\n"
           "  native-clear-failing SLOT FILE...  Clear a member's read repair suspension\n"
           "  native-job-start KIND FILE...  Begin persistent scrub or rebalance\n"
           "  native-job-start repair KIB_PER_SEC FILE...  Scrub and repair sealed bands\n"
           "  native-job-step FILE...   Advance maintenance through one logical zone\n"
           "  native-job-pause FILE...  Persist a maintenance pause\n"
           "  native-job-resume FILE... Finish native scrub/rebalance\n"
           "  native-job-cancel FILE... Cancel remaining maintenance work\n"
           "  native-replace SLOT NEWFILE FILE...  Enroll a native replacement (rebuild remains pending)\n"
           "  native-step FILE...       Advance native rebuild to the next checkpoint\n"
           "  native-resume FILE...     Finish native data and tail rebuild\n"
           "  native-pause FILE...      Persist rebuild pause after metadata enrollment\n"
           "  block-create-packed ID BLOCKS [--map-reserve-mib N] FILE...  Format with packed 4 KiB payloads and "
           "checkpointed record "
           "headers\n"
           "  block-create ID BLOCKS [--map-reserve-mib N] FILE...  Format an empty native volume for 4096-byte "
           "random I/O\n"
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
    tau::shora::cli::add_fs_commands(commands);
    tau::shora::cli::add_array_commands(commands);
    tau::shora::cli::add_migration_commands(commands);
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
