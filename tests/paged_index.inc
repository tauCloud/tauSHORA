// Included inside the main harness namespace to reuse durable media/oracle helpers.
PagedIndex::Value index_value(std::uint64_t n) {
    PagedIndex::Value value{};
    for (unsigned i=0;i<8;++i) value[i]=static_cast<std::uint8_t>(n>>(8*i));
    return value;
}
void index_apply(PagedIndex& index,std::initializer_list<PagedIndex::Change> changes) {
    index.apply(std::span(changes.begin(),changes.size()));
}
void batched_metadata_io() {
    Rig rig({Layout::raid5,4}, Store::media_size + 64 * PagedIndex::page_size);
    {
        PagedIndex index(rig.create(), 4096, 64, 1);
        rig.scheduler->trace.clear();
        index_apply(index, {{1,index_value(1)}, {64,index_value(64)}});
        for (const auto& dev : rig.devices) {
            const auto& trace = rig.scheduler->trace;
            check(std::count(trace.begin(), trace.end(), dev->identity() + ":flush") == 4,
                  "two leaves and their parent need one page barrier plus three root barriers");
        }
    }
    rig.restart();
    PagedIndex reopened(Store::assemble(rig.devices), 1);
    check(reopened.get(1) == index_value(1) && reopened.get(64) == index_value(64),
          "all pages of the batch survive reassembly");
    reopened.set_cache_pages(8);
    for (unsigned key : {1U,64U}) (void)reopened.get(key);
    auto warm = reopened.stats();
    for (unsigned key : {64U,1U,64U}) (void)reopened.get(key);
    check(reopened.stats().reads==warm.reads && warm.cached_pages>1, "active mapping working set hits in decoded metadata");
    reopened.set_cache_pages(1);
    check(reopened.stats().cached_pages==1, "lowering the runtime budget evicts decoded pages immediately");
    rejects([&] { reopened.set_cache_pages(0); });
    rejects([&] { reopened.set_cache_pages(PagedIndex::max_cache_pages+1); });
}

// Each device has an independent fault scheduler, as real adapters have independent I/O.
class ParallelMetadataDevice final : public Device {
public:
    std::shared_ptr<Scheduler> scheduler = std::make_shared<Scheduler>();
    MemoryDevice dev;
    bool sector_aligned = true;
    bool drop_auxiliary_writes = false;
    std::function<void()> on_first_write;
    explicit ParallelMetadataDevice(std::shared_ptr<Media> media) : dev(std::move(media),scheduler) {}
    const std::string& identity() const override { return dev.identity(); }
    std::uint64_t size() const override { return dev.size(); }
    mutable std::atomic<unsigned> auxiliary_reads{0};
    Bytes read(std::uint64_t pos, std::size_t len) const override {
        if (pos>=Store::media_size) ++auxiliary_reads;
        return dev.read(pos,len);
    }
    void write(std::uint64_t pos, std::span<const std::uint8_t> data) override {
        if (on_first_write) {
            auto first = std::move(on_first_write);
            first();
        }
        sector_aligned &= pos % 4096 == 0 && data.size() % 4096 == 0;
        if (!drop_auxiliary_writes || pos < Store::media_size) dev.write(pos,data);
    }
    void flush() override { dev.flush(); }
    bool independent_member_io() const override { return true; }
};
void cold_metadata_replica_distribution() {
    Rig rig({Layout::raid5,4},Store::media_size+128*PagedIndex::page_size);
    {
        PagedIndex index(rig.create(),4096,128,1);
        for (unsigned page=0;page<16;++page) index_apply(index,{{page*64,index_value(page)}});
    }
    rig.devices.clear();
    std::vector<std::shared_ptr<ParallelMetadataDevice>> copies;
    for (const auto& media : rig.media) {
        copies.push_back(std::make_shared<ParallelMetadataDevice>(media));
        rig.devices.push_back(copies.back());
    }
    PagedIndex index(Store::assemble(rig.devices,false),4);
    for (auto& copy : copies) copy->auxiliary_reads=0;
    for (unsigned page=0;page<16;++page)
        check(index.get(page*64)==index_value(page),"cold metadata replica retains its path and generation checks");
    for (const auto& copy : copies)
        check(copy->auxiliary_reads>=3,"cold mapping leaves use every healthy metadata replica");
}
void parallel_checkpoint_fault() {
    Rig rig({Layout::raid5,4});
    rig.devices.clear();
    std::mutex mutex;
    std::condition_variable ready;
    unsigned started = 0;
    std::vector<std::shared_ptr<ParallelMetadataDevice>> devices;
    for (const auto& media : rig.media) {
        devices.push_back(std::make_shared<ParallelMetadataDevice>(media));
        devices.back()->on_first_write = [&] {
            std::unique_lock lock(mutex);
            ++started;
            ready.notify_all();
            require(ready.wait_for(lock, std::chrono::seconds(5), [&] { return started == rig.config.members; }),
                    Errc::io, "independent checkpoint replicas did not start concurrently");
        };
        rig.devices.push_back(devices.back());
    }
    {
        auto store = rig.create();
        store.commit(Bytes{17});
        for (auto& dev : devices) {
            check(dev->sector_aligned, "checkpoint writes avoid 4Kn read-modify-write");
            dev->scheduler->trace.clear();
        }
        auto& fault = *devices.back()->scheduler;
        fault.plan = FaultPlan{fault.events + 3, Fault::io_error}; // preparation flush
        rejects([&] { store.commit(Bytes{99}); });
        check(!store.writable(), "parallel preparation failure fences writer");
        for (const auto& dev : devices)
            check(dev->scheduler->trace.size() == 4, "every prepared sibling joined, no certificate published");
    }
    rig.restart();
    check(Store::assemble(rig.devices).payload() == Bytes{17}, "old checkpoint survives failed parallel preparation");
}
void paged_index_tests() {
    for (auto config:layouts) {
        Rig rig(config,Store::media_size+256*PagedIndex::page_size);
        std::map<std::uint64_t,PagedIndex::Value> oracle;
        {
            PagedIndex index(rig.create(),UINT64_MAX,256,1);
            std::vector<PagedIndex::Change> batch;
            for (auto key:{0ULL,63ULL,64ULL,4095ULL,4096ULL,1ULL<<60,UINT64_MAX-1ULL}) {
                auto value=index_value(key); batch.push_back({key,value}); oracle[key]=value;
            }
            index.apply(batch);
            check(index.stats().entries==oracle.size() && index.stats().height==10,"sparse 64-bit domain without full logical map");
            for (const auto& [key,value]:oracle) {
                auto before=index.stats().reads;
                check(index.get(key)==value,"sparse paged lookup");
                check(index.stats().reads-before<=11 && index.stats().cached_pages<=1,"bounded cold lookup and one-page cache");
            }
            check(index.get(1)==std::nullopt && index.get(0)==PagedIndex::Value{},"zero value differs from absent key");
            check(index.stats().allocator_bytes==32,"allocator scales with arena rather than logical address domain");
            auto events=rig.scheduler->events;
            index.apply(batch); index_apply(index,{{1,std::nullopt}});
            rejects([&] { index_apply(index,{{1,index_value(1)},{1,index_value(2)}}); });
            rejects([&] { index_apply(index,{{UINT64_MAX,index_value(1)}}); });
            rejects([&] { index.get(UINT64_MAX); });
            rejects([&] { index.apply({}); });
            std::vector<PagedIndex::Change> oversized(65); rejects([&] { index.apply(oversized); });
            check(events==rig.scheduler->events && index.writable(),"no-op/invalid requests cannot write or fence index");
            // Wrap the allocator repeatedly, prune paths and reopen from HDD only.
            for (unsigned round=0;round<80;++round) {
                auto value=index_value(round+100); index_apply(index,{{64,value},{4096,std::nullopt}});
                oracle[64]=value; oracle.erase(4096);
                index_apply(index,{{4096,index_value(round)}}); oracle[4096]=index_value(round);
            }
            index.scrub();
        }
        rig.restart();
        { PagedIndex index(Store::assemble(rig.devices),2);
          for (const auto& [key,value]:oracle) check(index.get(key)==value,"reused pages reopen without RAM state");
          index.scrub();
          std::vector<PagedIndex::Change> erase; for (const auto& [key,value]:oracle) { (void)value; erase.push_back({key,std::nullopt}); }
          index.apply(erase); check(!index.stats().entries && !index.stats().used_pages,"empty subtrees reclaim all reachable pages"); }
        rig.restart(); { PagedIndex index(Store::assemble(rig.devices),1); check(!index.get(64),"empty root survives reopen"); index.scrub(); }
    }
    // Recovery summaries exceed the former 4 KiB context limit and must
    // remain protected across root-only publication and HDD-only assembly.
    for (auto config:layouts) {
        Rig rig(config,Store::media_size+64*PagedIndex::page_size);
        Bytes context(PagedIndex::max_context,113);
        { PagedIndex index(rig.create(),128,64,1);
          index.apply({},context); auto events=rig.scheduler->events;
          rejects([&] { index.apply({},Bytes(PagedIndex::max_context+1)); });
          check(index.writable() && rig.scheduler->events==events,"oversized context fails before mutation"); }
        rig.restart(); { PagedIndex index(Store::assemble(rig.devices),1);
          check(index.context()==context,"32 KiB root context survives HDD-only assembly"); index.scrub(); }
    }
    // Deterministic logical oracle includes sparse paths, mixed atomic batches,
    // deletion of absent keys, and frequent cache-free recovery.
    Rig random({Layout::raid5,3},Store::media_size+128*PagedIndex::page_size);
    auto index=std::make_unique<PagedIndex>(random.create(),4096,128,2);
    std::map<std::uint64_t,PagedIndex::Value> oracle; std::mt19937 rng(1516);
    for (unsigned round=0;round<120;++round) {
        std::map<std::uint64_t,std::optional<PagedIndex::Value>> selected;
        for (unsigned i=0;i<8;++i) {
            auto key=std::uint64_t(rng()%4096);
            selected[key]=(rng()%3) ? std::optional(index_value(rng())) : std::nullopt;
        }
        std::vector<PagedIndex::Change> changes;
        for (const auto& [key,value]:selected) {
            changes.push_back({key,value}); if (value) oracle[key]=*value; else oracle.erase(key);
        }
        index->apply(changes);
        if (round%7==0) { index.reset(); random.restart(); index=std::make_unique<PagedIndex>(Store::assemble(random.devices),2); }
        for (unsigned i=0;i<64;++i) {
            auto key=std::uint64_t(rng()%4096); auto it=oracle.find(key);
            check(index->get(key)==(it==oracle.end() ? std::nullopt : std::optional(it->second)),"seeded paged-index logical oracle");
        }
        check(index->stats().entries==oracle.size() && index->stats().cached_pages<=2,"bounded cache and count under random history");
    }
    index->scrub();
    // Readers exercise LRU mutation concurrently with a publishing writer.
    index_apply(*index,{{4095,index_value(99)}});
    std::atomic<bool> failed=false; std::vector<std::thread> threads;
    for (unsigned i=0;i<2;++i) threads.emplace_back([&] {
        try { for (unsigned j=0;j<500;++j) if (index->get(4095)!=index_value(99)) failed=true; }
        catch (...) { failed=true; }
    });
    for (unsigned j=0;j<40;++j) index_apply(*index,{{0,index_value(j)}});
    for (auto& thread:threads) thread.join();
    check(!failed && index->get(0)==index_value(39),"concurrent reader cache and publication remain serialized"); index->scrub();
    // Reserve exhaustion is detected before any media mutation, even after
    // several prospective pages have been allocated in the planning pass.
    Rig tiny({Layout::mirror,2},Store::media_size+8*PagedIndex::page_size);
    {
        PagedIndex index(tiny.create(),4096,8,1); index_apply(index,{{0,index_value(1)},{64,index_value(2)}});
        auto events=tiny.scheduler->events;
        rejects([&] { index_apply(index,{{128,index_value(3)},{192,index_value(4)},{256,index_value(5)},{320,index_value(6)}}); });
        check(events==tiny.scheduler->events && index.writable() && !index.get(128),"ENOSPC rolls back plan without media writes");
        index_apply(index,{{0,index_value(9)}}); index.scrub();
    }
    tiny.restart(); { PagedIndex index(Store::assemble(tiny.devices),1); check(index.get(0)==index_value(9),"writer continues after rejected reservation"); }
    // Corruption on one member is a read fallback, never scrub success.
    Rig corrupt({Layout::raid6,4},Store::media_size+32*PagedIndex::page_size);
    { PagedIndex index(corrupt.create(),4096,32,1); index_apply(index,{{0,index_value(7)},{64,index_value(8)}}); }
    auto original=corrupt.media[0]->bytes;
    for (std::size_t at=Store::media_size;at<original.size();at+=PagedIndex::page_size) corrupt.media[0]->bytes[at]^=1;
    corrupt.restart(); { PagedIndex index(Store::assemble(corrupt.devices),1); check(index.get(64)==index_value(8),"bad replica bypassed during page lookup"); rejects([&] { index.scrub(); }); }
    for (auto& m:corrupt.media) for (std::size_t at=Store::media_size;at<m->bytes.size();at+=PagedIndex::page_size) m->bytes[at]=original[at]^1;
    corrupt.restart(); rejects([&] { PagedIndex index(Store::assemble(corrupt.devices),1); });
    // Generic Store replacement publishes only checkpoint banks. It cannot
    // certify auxiliary index pages as rebuilt or authorize further writes.
    Rig replacement({Layout::mirror,2},Store::media_size+32*PagedIndex::page_size);
    { PagedIndex index(replacement.create(),4096,32,1); index_apply(index,{{64,index_value(7)}}); }
    replacement.restart();
    auto fresh=std::make_shared<Media>("paged-replacement",replacement.media[0]->bytes.size());
    auto device=std::make_shared<MemoryDevice>(fresh,replacement.scheduler);
    { auto store=Store::assemble(replacement.devices); store.begin_replacement({{0,device}}); complete_maintenance(store); }
    replacement.devices={device,replacement.devices[1]};
    { PagedIndex index(Store::assemble(replacement.devices),1);
      check(index.get(64)==index_value(7) && !index.writable(),"unqualified member replacement retains recovery reads but fences writes");
      auto events=replacement.scheduler->events;
      rejects([&] { index_apply(index,{{65,index_value(8)}}); }); rejects([&] { index.scrub(); });
      check(events==replacement.scheduler->events,"replacement fence issues no writes"); }
    Rig dirty({Layout::mirror,2},Store::media_size+8*PagedIndex::page_size);
    dirty.media[0]->bytes.back()=1;
    rejects([&] { PagedIndex index(dirty.create(),64,2,1); });
    check(!dirty.scheduler->events,"format never adopts dirty auxiliary bytes outside arena");
    Rig small({Layout::mirror,2},Store::media_size+8*PagedIndex::page_size);
    rejects([&] { PagedIndex index(small.create(),UINT64_MAX,8,1); });
    check(!small.scheduler->events,"invalid geometry rejected without writes");
    // Real FileDevice ownership and independent-process recovery.
    TempDirectory dir; std::vector<std::string> paths;
    for (unsigned i=0;i<2;++i) paths.push_back((dir.path/("member-"+std::to_string(i))).string());
    auto child=::fork(); check(child>=0,"fork paged index writer");
    if (!child) {
        try {
            std::vector<std::shared_ptr<Device>> files;
            for (const auto& path:paths) files.push_back(FileDevice::create(path,Store::media_size+32*PagedIndex::page_size));
            PagedIndex index(Store::create(files,{Layout::mirror,2},"paged-process"),UINT64_MAX,32,1);
            index_apply(index,{{UINT64_MAX-1,index_value(99)}}); ::_exit(0);
        } catch (...) { ::_exit(1); }
    }
    int status=0; check(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status),"child publishes index without destructor");
    std::vector<std::shared_ptr<Device>> files; for (auto it=paths.rbegin();it!=paths.rend();++it) files.push_back(FileDevice::open(*it));
    PagedIndex reopened(Store::assemble(files,false),1);
    check(reopened.get(UINT64_MAX-1)==index_value(99) && !reopened.writable(),"HDD-only process restart/reordered read-only members"); reopened.scrub();
}
void paged_index_faults() {
    std::size_t scenarios=0;
    for (auto config:layouts) {
        Rig base(config,Store::media_size+16*PagedIndex::page_size);
        { PagedIndex index(base.create(),4096,16,1); index_apply(index,{{0,index_value(1)},{64,index_value(2)},{128,index_value(3)}}); }
        std::vector<std::vector<PagedIndex::Change>> operations{
            {{0,index_value(4)},{64,std::nullopt},{192,index_value(5)}},
            {{0,std::nullopt},{64,std::nullopt},{128,std::nullopt}}};
        for (const auto& changes:operations) {
            Rig control(base); { PagedIndex index(Store::assemble(control.devices),1); index.apply(changes); }
            auto events=control.scheduler->events;
            std::vector<std::set<std::uint32_t>> losses{{}};
            for (std::uint32_t i=0;i<config.members;++i) {
                losses.push_back({i});
                if (config.parity()==2) for (std::uint32_t j=i+1;j<config.members;++j) losses.push_back({i,j});
            }
            for (auto fault:{Fault::crash_before,Fault::crash_after,Fault::torn,Fault::dropped,Fault::io_error}) for (std::size_t point=0;point<=events;++point) {
                Rig cut(base); bool ack=false;
                { PagedIndex index(Store::assemble(cut.devices),1); cut.scheduler->plan=FaultPlan{point,fault,511};
                  try { index.apply(changes); ack=true; } catch (const PowerCut&) {} catch (const Error& e) { check(e.code==Errc::io,"expected index persistence I/O fault"); }
                  if (!ack) { check(!index.writable(),"failed publication fences writer"); rejects([&] { index.get(0); }); rejects([&] { index.apply(changes); }); } }
                for (const auto& missing:losses) {
                    cut.restart(missing); PagedIndex index(Store::assemble(cut.devices),1);
                    bool old=true,next=true;
                    for (auto key:{0ULL,64ULL,128ULL,192ULL}) {
                        std::optional<PagedIndex::Value> before;
                        if (key<192) before=index_value(key/64+1);
                        auto after=before; for (const auto& c:changes) if (c.key==key) after=c.value;
                        auto actual=index.get(key); old &= actual==before; next &= actual==after;
                    }
                    check(next || (!ack && old),"batch is wholly old/new after crash and maximum member loss");
                    if (!missing.empty()) check(!index.writable(),"missing members prohibit index writes");
                    ++scenarios;
                }
                cut.restart();
                { auto store=Store::assemble(cut.devices);
                  if (!store.healthy()) { store.begin_repair(); complete_maintenance(store); }
                  PagedIndex index(std::move(store),1);
                  for (unsigned round=0;round<5;++round) index_apply(index,{{0,index_value(100+round)},{64,index_value(round)}});
                  index.scrub(); }
                cut.restart(); { PagedIndex index(Store::assemble(cut.devices),1); check(index.get(0)==index_value(104),"post-crash page reuse survives another restart"); }
            }
        }
    }
    std::cout << "  " << scenarios << " paged-index crash/member-loss recovery scenarios\n";
}
