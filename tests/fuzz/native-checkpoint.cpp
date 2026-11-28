#include <tau/shora/raid/stripe_array.hpp>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/random.h>

using namespace tau::shora;
namespace {
thread_local bool fixture_entropy=false;
thread_local std::uint64_t entropy_state=0;
struct Fixture {
    std::vector<std::shared_ptr<Media>> metadata;
    std::vector<std::shared_ptr<ZonedMedia>> data;
    std::vector<std::shared_ptr<Device>> md;
    std::vector<std::shared_ptr<ZonedDevice>> zd;
    std::shared_ptr<Scheduler> scheduler;
    Bytes checkpoint;

    void connect() {
        scheduler=std::make_shared<Scheduler>(); md.clear(); zd.clear();
        for (const auto& m:metadata) md.push_back(std::make_shared<MemoryDevice>(m,scheduler));
        for (const auto& d:data) zd.push_back(std::make_shared<MemoryZonedDevice>(d,scheduler));
    }
    void member(const std::string& id) {
        metadata.push_back(std::make_shared<Media>(id,Store::media_size+1024*1024));
        data.push_back(std::make_shared<ZonedMedia>(id,PhysicalGeometry{512,128,120,0,0},4));
    }
    Fixture(RaidConfig config,unsigned format,unsigned job) {
        for (unsigned i=0;i<config.members;++i) member("member-"+std::to_string(i));
        connect();
        {
            NativeArray array(Store::create(md,config,"fuzz-native"),zd,3,4096,format==2);
            array.create_volume("v",2);
            array.append_volume("v",0,Bytes(3*4096+512,37));
            array.manage_volume("v",0,ZoneOp::close);
            array.append_volume("v",1,Bytes(512,41));
            if (format) {
                auto lease=array.acquire_volume("v");
                array.create_index("v","user",16,16,lease);
                PagedIndex::Value value{}; value[0]=43;
                std::array<PagedIndex::Change,1> changes{{{3,value}}};
                array.index_apply("v","user",changes,Bytes{47},lease);
            }
            if (job==1) {
                array.begin_maintenance(NativeMaintenanceKind::rebalance);
                array.pause_maintenance(true);
            } else if (job==2) {
                member("replacement");
                auto m=std::make_shared<MemoryDevice>(metadata.back(),scheduler);
                auto d=std::make_shared<MemoryZonedDevice>(data.back(),scheduler);
                array.begin_replacement({{0,{m,d}}});
                unsigned steps=0;
                while (!array.writable()) {
                    array.step_rebuild(4096);
                    require(++steps<10000,Errc::resource,"fuzz fixture enrollment did not finish");
                }
                require(array.rebuild_status().has_value(),Errc::corrupt,"fuzz fixture lost active rebuild");
                array.pause_rebuild(true);
            }
        }
        connect(); checkpoint=Store::assemble(md,false).payload();
        // Every generated fixture must reach the public assembly and inspection
        // path before it is used as a mutation seed.
        NativeArray reopened(Store::assemble(md,false),zd);
        require(reopened.report_zones().size()==3 && reopened.volume_ids()==std::vector<std::string>{"v"},
                Errc::corrupt,"invalid fuzz fixture");
    }
    Fixture(const Fixture& other) : checkpoint(other.checkpoint) {
        for (const auto& m:other.metadata) metadata.push_back(std::make_shared<Media>(*m));
        for (const auto& d:other.data) data.push_back(std::make_shared<ZonedMedia>(*d));
        connect();
    }
};
const std::vector<Fixture>& fixtures() {
    static const auto values=[] {
        std::vector<Fixture> result; result.reserve(27);
        for (auto config:{RaidConfig{Layout::mirror,2},RaidConfig{Layout::raid5,3},RaidConfig{Layout::raid6,4}})
            for (unsigned format=0;format<3;++format)
                for (unsigned job=0;job<3;++job) result.emplace_back(config,format,job);
        return result;
    }();
    return values;
}
std::size_t offset(std::span<const std::uint8_t> input) {
    return std::size_t(input[0]) | (std::size_t(input[1])<<8);
}
Bytes mutate(const Bytes& base,std::span<const std::uint8_t> input) {
    Bytes result=base;
    if (input.empty()) return result;
    const auto mode=input[0]%5; input=input.subspan(1);
    if (mode==0) {
        // Offset/XOR programs preserve process-local index incarnation UUIDs.
        while (input.size()>=3) {
            auto at=offset(input); if (at<result.size()) result[at]^=input[2];
            input=input.subspan(3);
        }
    } else if (mode==1 && input.size()>=2) {
        auto at=offset(input); input=input.subspan(2);
        if (at<result.size()) std::copy_n(input.begin(),std::min(input.size(),result.size()-at),result.begin()+at);
    } else if (mode==2 && input.size()>=2) {
        result.resize(std::min(offset(input),result.size()));
    } else if (mode==3) {
        auto size=std::min(input.size(),Store::max_payload-result.size());
        result.insert(result.end(),input.begin(),input.begin()+size);
    } else if (mode==4) result.assign(input.begin(),input.end());
    return result;
}
}

// Only this fuzz executable wraps getrandom, and only fixture construction
// uses deterministic bytes. Production targets retain the actual OS entropy.
extern "C" ssize_t __real_getrandom(void*,std::size_t,unsigned);
extern "C" ssize_t __wrap_getrandom(void* buffer,std::size_t size,unsigned flags) {
    if (!fixture_entropy) return __real_getrandom(buffer,size,flags);
    auto* bytes=static_cast<std::uint8_t*>(buffer);
    for (std::size_t i=0;i<size;++i) {
        auto value=(entropy_state+=0x9e3779b97f4a7c15ULL);
        value=(value^(value>>30))*0xbf58476d1ce4e5b9ULL;
        value=(value^(value>>27))*0x94d049bb133111ebULL;
        bytes[i]=static_cast<std::uint8_t>(value^(value>>31));
    }
    return static_cast<ssize_t>(size);
}
extern "C" int LLVMFuzzerInitialize(int* argc,char*** argv) {
    fixture_entropy=true; entropy_state=0;
    const auto& seeds=fixtures();
    fixture_entropy=false;
    for (int i=1;i<*argc;++i) {
        std::string_view argument=(*argv)[i]; constexpr std::string_view prefix="--write-seeds=";
        if (!argument.starts_with(prefix)) continue;
        std::filesystem::path path(argument.substr(prefix.size()));
        require(!path.empty() && !std::filesystem::exists(path),Errc::invalid,"seed directory must be new");
        std::filesystem::create_directories(path);
        for (std::size_t n=0;n<seeds.size();++n) {
            std::ofstream output(path/("fixture-"+std::to_string(n)),std::ios::binary);
            std::array<char,2> bytes{static_cast<char>(n),0};
            output.write(bytes.data(),bytes.size());
            require(bool(output),Errc::io,"cannot write fuzz seed");
            std::cout<<"fixture "<<n<<" checkpoint_bytes="<<seeds[n].checkpoint.size()
                     <<" crc32c="<<crc32c(seeds[n].checkpoint)<<'\n';
        }
        std::cout<<"Wrote "<<seeds.size()<<" native v3/v4/v5, mirror/RAID5/RAID6, idle/maintenance/rebuild seeds\n";
        std::exit(0);
    }
    return 0;
}
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,std::size_t size) {
    if (!size || size>Store::max_payload) return 0;
    const auto& seeds=fixtures();
    Fixture copy(seeds[data[0]%seeds.size()]);
    auto checkpoint=mutate(copy.checkpoint,std::span(data+1,size-1));
    try {
        { auto store=Store::assemble(copy.md); store.commit(checkpoint); }
        // Store CRCs and certificates are valid, so coverage reaches the native
        // parser rather than stopping at the outer integrity envelope.
        NativeArray array(Store::assemble(copy.md,false),copy.zd);
        const auto zones=array.report_zones();
        for (std::size_t i=0;i<std::min<std::size_t>(zones.size(),4);++i)
            (void)array.read(zones[i].start,1);
        for (const auto& name:array.volume_ids()) (void)array.report_volume(name);
        if (array.has_index("user")) (void)array.index_get("user",3);
        if (!array.rebuild_status()) array.scrub();
    } catch (const Error&) {
        // Malformed or physically inconsistent checkpoints must fail closed.
        // Other exceptions, sanitizer findings, hangs and allocation failures
        // are findings; never convert those to successful input rejection.
    }
    return 0;
}
