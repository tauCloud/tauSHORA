#include <tau/shora/fs/logged_session.hpp>
#include <tau/shora/fs/shora_fs.hpp>
#include <tau/shora/fs/write_log_fence.hpp>
#include "../support/cases.hpp"
#include "../support/v9.hpp"

namespace tau::shora::test
{
namespace
{
namespace wl = write_log;
using fence = write_log_fence;
using mode = shora_fs::mode;

const byte_buffer& contents()
{
    static const byte_buffer data(5_KiB, 0x59);
    return data;
}

// Share durable pages between cuts. Only the checkpoint banks and
// small log images need private copies for each failed publication.
v9_rig fresh()
{
    return v9_rig({raid_layout::mirror, 2}, 6, 16_MiB, {4096, 32, 28, 2, 4});
}

struct log_set
{
    std::array<std::shared_ptr<memory_device>, 2> legs{};

    log_set(const v9_rig& rig, bool mirror)
    {
        for (unsigned i = 0; i < (mirror ? 2U : 1U); ++i)
        {
            auto image = std::make_shared<media_image>("log-" + std::to_string(i), 32_KiB);
            legs[i] = std::make_shared<memory_device>(image, rig.metadata.scheduler);
        }
    }

    log_set(
        const v9_rig& rig,
        const log_set& live,
        power_cut_policy policy = power_cut_policy::drop_all,
        std::uint64_t seed = 0
    )
    {
        for (unsigned i = 0; i < legs.size(); ++i)
        {
            if (live.legs[i])
            {
                auto image = live.legs[i]->crash_image(policy, device_seed(seed, 2, i));
                legs[i] = std::make_shared<memory_device>(image, rig.metadata.scheduler);
            }
        }
    }

    wl::devices devices() const
    {
        return {legs[0], legs[1]};
    }
};

zoned_file_set members(const v9_rig& rig)
{
    return {rig.metadata.devices, rig.devices};
}

void populate(v9_rig& rig, unsigned version = 9, unsigned format = 3)
{
    array_options options{};
    options.format_version = version;
    {
        stripe_array array(rig.metadata.create(), rig.devices, 4, 4096, false, options);
        array.create_volume("vol", 3);
        array.create_volume("other", 1);
        const shora_fs other(array, "other", mode::format, 32, 3);
        shora_fs fs(array, "vol", mode::format, 32, format);
        fs.write(fs.create("file").ino, 4096, contents());
        // Leave the last edit in the journal. Neither transition may lose
        // this edit or publish a new native journal epoch over it.
        fs.sync();
    }
    rig.restart();
}

wl::binding bind_log(const v9_rig& rig, const log_set& logs)
{
    return fence::bind(members(rig), "vol", logs.devices(), logs.legs[1] ? fence::mode::mirror : fence::mode::single);
}

void detach(const v9_rig& rig, const log_set& logs)
{
    fence::detach(members(rig), "vol", logs.devices());
}

void verify_data(const v9_rig& rig)
{
    stripe_array array(checkpoint_store::assemble(rig.metadata.devices, false), rig.devices);
    const shora_fs fs(array, "vol", mode::check);
    check(
        fs.lookup("file").value().ino == 2 && fs.read(2, 4096, contents().size()) == contents()
            && fs.read(2, 0, 4096) == byte_buffer(4096),
        "fence changed the recovered file"
    );
}

// Decode the old selection field independently. A failure of the new
// mount alone would say nothing about a binary predating the fence.
void banks(const v9_rig& rig, bool bound)
{
    for (const auto& device : rig.metadata.devices)
    {
        for (unsigned bank = 0; bank < 2; ++bank)
        {
            const auto cert = unframe(device->read(bank * checkpoint_store::bank_size, checkpoint_store::page_size));
            decoder record{cert};
            check(record.u8() == 2, "not a checkpoint certificate");
            const auto descriptor = record.blob();
            decoder d{descriptor};
            (void)d.string();
            (void)d.u8();
            (void)d.u32();
            check(d.u64() % 2 == bank, "wrong certificate bank");
            (void)d.u64();
            const auto features = d.u64();
            check(
                bound ? features == 9 : features == 1 || features == 3,
                "old checkpoint reader would select the wrong mode"
            );
        }
    }
}

void refused(const v9_rig& rig)
{
    for (bool writer : {false, true})
    {
        try
        {
            checkpoint_store::assemble(rig.metadata.devices, writer);
            check(false, "bound store escaped to a raw reader");
        }
        catch (const error& e)
        {
            check(
                e.code == errc::unsupported && std::string_view(e.what()).find("write log") != std::string_view::npos,
                "missing write log diagnostic"
            );
        }
    }
}

void repair_journal()
{
    auto rig = fresh();
    populate(rig);
    const auto offset = checkpoint_store::media_size + rig.open(false)->journal_layout().region_offset;
    const log_set logs(rig, false);
    const auto config = bind_log(rig, logs);
    const auto head = wl::inspect(config, logs.devices()).selected;
    rig.metadata.media[0]->corrupt(offset + journal_format::header_bytes + 1);
    v9_rig lost(rig);
    const log_set copy(lost, logs);
    lost.metadata.media[1]->corrupt(offset + journal_format::header_bytes + 1);
    rejects([&] { fence::repair(members(lost), "vol", copy.devices()); });
    check(!lost.metadata.scheduler->events, "folded a lost journal group");
    const auto report = fence::repair(members(rig), "vol", logs.devices());
    check(
        report.resolved() && report.counts.at(static_cast<std::size_t>(damage_kind::journal_copy)),
        "missed the damaged pre-bind journal"
    );
    check(wl::inspect(config, logs.devices()).selected == head, "journal repair moved single log head");
    detach(rig, logs);
    verify_data(rig);
}

void cuts(bool mirror, bool binding)
{
    auto base = fresh();
    populate(base);
    const log_set initial(base, mirror);
    if (!binding)
    {
        bind_log(base, initial);
    }
    auto exercise = [&](v9_rig& rig, const log_set& logs)
    {
        if (binding)
        {
            bind_log(rig, logs);
        }
        else
        {
            detach(rig, logs);
        }
    };
    v9_rig control(base);
    const log_set control_logs(control, initial);
    exercise(control, control_logs);
    banks(control, binding);
    const auto events = control.metadata.scheduler->events;
    check(
        events
            && (!binding
                || std::ranges::any_of(
                    control.metadata.scheduler->trace,
                    [](const auto& event) { return event.find(":fua:") != std::string::npos; }
                )),
        "missing fence events"
    );
    for (std::size_t site = 0; site < events; ++site)
    {
        for (auto fault :
             {fault_kind::crash_before,
              fault_kind::crash_after,
              fault_kind::dropped,
              fault_kind::torn,
              fault_kind::io_error})
        {
            v9_rig live(base);
            const log_set logs(live, initial);
            auto& scheduler = *live.metadata.scheduler;
            constexpr std::array<std::size_t, 5> tears{7, 129, 511, 1024, 4095};
            scheduler.plan = fault_plan{site, fault, tears[site % tears.size()]};
            bool fired = false;
            try
            {
                exercise(live, logs);
            }
            catch (const power_cut_event&)
            {
                fired = true;
            }
            catch (const error& e)
            {
                if (fault != fault_kind::io_error || e.code != errc::io)
                {
                    throw;
                }
                fired = true;
            }
            check(fired && scheduler.events == site + 1, "missed fence cut");
            for (auto policy :
                 {power_cut_policy::drop_all,
                  power_cut_policy::persist_all,
                  power_cut_policy::prefix,
                  power_cut_policy::random_subset})
            {
                const auto seed = site * 37 + 11;
                auto cold = live.fork(policy, seed);
                const log_set restarted(cold, logs, policy, seed);
                try
                {
                    verify_data(cold);
                }
                catch (const error& e)
                {
                    check(e.code == errc::unsupported, "neither ordinary nor fenced checkpoint survived");
                    refused(cold);
                }
                exercise(cold, restarted);
                banks(cold, binding);
                if (binding)
                {
                    refused(cold);
                    detach(cold, restarted);
                }
                verify_data(cold);
            }
        }
    }
}
} // namespace

void write_log_fence_tests()
{
    auto rig = fresh();
    populate(rig);
    const log_set logs(rig, true);
    const auto devices = logs.devices();
    if (per_request_durability)
    {
        rejects([&] { bind_log(rig, logs); });
        return;
    }
    for (const auto physical : {512U, 4096U})
    {
        auto base = fresh();
        populate(base);
        auto pair = log_set(base, true);
        pair.legs[1] = std::make_shared<memory_device>(
            std::make_shared<media_image>("log-1", 32_KiB),
            base.metadata.scheduler,
            physical
        );
        const auto media = pair.devices();
        const auto group = members(base);
        check(wl::frame_alignment(media) == physical, "ignored physical block on second leg");
        const auto requested = physical == 512 ? 4096U : 512U;
        auto bind = [&](std::uint32_t block) { return fence::bind(group, "vol", media, fence::mode::mirror, block); };
        rejects([&] { bind(1024); });
        check(bind(requested).alignment == requested, "ignored explicit log block");
        rejects([&] { bind(physical); });
        check(bind_log(base, pair).alignment == requested, "retry changed log block");
        {
            // A used log keeps a receipt on detach. The retry below then
            // has only the heads to tell which layout was bound.
            logged_session fs(group, "vol", media, logged_session::mode::writable);
            fs.set_attributes(2, {});
            fs.drain();
        }
        detach(base, pair);
        detach(base, pair);
        const log_set automatic(base, true);
        check(bind_log(base, automatic).alignment == 512, "missed automatic compact layout");
    }
    for (bool legacy : {false, true})
    {
        auto old = fresh();
        populate(old, legacy ? 8 : 9, legacy ? 3 : 2);
        rejects([&] { bind_log(old, logs); });
        check(!old.metadata.scheduler->events, "changed incompatible volume");
    }
    repair_journal();
    const auto original = checkpoint_store::assemble(rig.metadata.devices, false).payload();
    const auto group = members(rig);
    rejects([&] { fence::bind(group, "vol", {devices[0], nullptr}); });
    rejects([&] { fence::bind(group, "vol", {devices[0], devices[0]}); });
    rejects([&] { fence::bind(group, "vol", {group.metadata[0], devices[1]}); });
    {
        const auto lease = devices[0]->try_acquire_writer();
        rejects([&] { bind_log(rig, logs); });
    }
    {
        const auto lease = checkpoint_store::assemble(group.metadata);
        rejects([&] { bind_log(rig, logs); });
    }
    check(!rig.metadata.scheduler->events, "failed preflight performed I/O");
    v9_rig returned(rig);
    const auto config = bind_log(rig, logs);
    check(wl::inspect(config, devices).selected.generation == 1, "invalid initial log");
    check(bind_log(rig, logs).epoch == config.epoch, "retry changed epoch");
    banks(rig, true);
    refused(rig);
    const auto before = rig.metadata.scheduler->events;
    for (unsigned member = 0; member < 2; ++member)
    {
        for (unsigned bank = 0; bank < 2; ++bank)
        {
            v9_rig damaged(rig);
            damaged.restart({member});
            damaged.metadata.devices.front()->write_durable(bank * checkpoint_store::bank_size, byte_buffer(4096));
            refused(damaged);
            rejects([&] { detach(damaged, logs); });
        }
    }
    // A returning pre-bind member lacks the current prepared shard and
    // predecessor, even though its adapter still has the right name.
    returned.metadata.media[0] = std::make_shared<v9_media>(*rig.metadata.media[0]);
    returned.restart();
    refused(returned);
    const log_set corresponding(returned, logs);
    rejects([&] { fence::repair(members(returned), "vol", corresponding.devices()); });
    check(!returned.metadata.scheduler->events, "certified stale member");
    rejects([&] { detach(returned, corresponding); });
    rejects([&] { bind_log(returned, corresponding); });
    auto recreated = fresh();
    populate(recreated);
    rejects([&] { bind_log(recreated, logs); });
    rejects([&] { detach(recreated, logs); });
    rejects([&] { fence::detach(group, "other", devices); });
    rejects([&] { fence::detach(group, "vol", {devices[1], devices[0]}); });
    rejects([&] { fence::detach(group, "vol", {devices[0], devices[0]}); });
    rejects([&] { fence::detach(group, "vol", {devices[0], nullptr}); });
    rejects([&] { fence::detach(group, "vol", {}); });
    const log_set blank(rig, true);
    rejects([&] { detach(rig, blank); });
    rejects([&] { bind_log(rig, blank); });
    check(rig.metadata.scheduler->events == before, "bad log changed media");
    const log_set stale(rig, logs);
    detach(rig, logs);
    detach(rig, logs);
    banks(rig, false);
    verify_data(rig);
    check(checkpoint_store::assemble(group.metadata, false).payload() == original, "native root changed");
    rejects([&] { bind_log(rig, logs); });
    const auto next = bind_log(rig, blank);
    check(next.epoch != config.epoch, "epoch reused");
    rejects([&] { detach(rig, stale); });
    rejects([&] { fence::detach(group, "vol", {blank.legs[0], stale.legs[1]}); });
    auto corrupt = blank.devices();
    corrupt[1]->write_durable(4096, byte_buffer(4096));
    const auto torn = rig.metadata.scheduler->events;
    rejects([&] { fence::repair(group, "vol", corrupt); });
    check(rig.metadata.scheduler->events == torn, "scrub changed torn heads");
    rejects([&] { detach(rig, blank); });
    rejects([&] { bind_log(rig, blank); });
    {
        wl::writer writer(next, blank.devices());
        const wl::item item{wl::item_type::metadata, contents()};
        writer.append(wl::operation::write, {&item, 1});
        writer.commit();
    }
    const auto invalid = rig.metadata.scheduler->events;
    rejects([&] { fence::repair(group, "vol", corrupt); });
    check(rig.metadata.scheduler->events == invalid, "scrub accepted an invalid filesystem transaction");
    rejects([&] { detach(rig, blank); });
    refused(rig);
}

void write_log_fence_cuts()
{
    if (!per_request_durability)
    {
        for (bool mirror : {false, true})
        {
            cuts(mirror, true);
            cuts(mirror, false);
        }
    }
}
} // namespace tau::shora::test
