// Focused maximum-size data/map handoff crash test; no external devices.
#include <tau/shora/block/block_volume.hpp>
#include <iostream>
#include <set>
using namespace tau::shora;
namespace {
unsigned checks=0;
void check(bool ok,const char* message) { ++checks; require(ok,Errc::corrupt,message); }
struct Rig {
    RaidConfig config;
    std::vector<std::shared_ptr<Media>> metadata;
    std::vector<std::shared_ptr<ZonedMedia>> data;
    std::shared_ptr<Scheduler> scheduler;
    std::vector<std::shared_ptr<Device>> md;
    std::vector<std::shared_ptr<ZonedDevice>> zd;
    explicit Rig(RaidConfig c):config(c) {
        for (unsigned i=0;i<c.members;++i) {
            auto id="disk-"+std::to_string(i);
            metadata.push_back(std::make_shared<Media>(id,Store::media_size+1024*1024));
            data.push_back(std::make_shared<ZonedMedia>(id,PhysicalGeometry{512,2048,2048,0,0},6));
        }
        restart();
    }
    Rig(const Rig& other):config(other.config) {
        for (const auto& m:other.metadata) metadata.push_back(std::make_shared<Media>(*m));
        for (const auto& d:other.data) data.push_back(std::make_shared<ZonedMedia>(*d));
        restart();
    }
    void restart(const std::set<unsigned>& missing={}) {
        md.clear(); zd.clear(); scheduler=std::make_shared<Scheduler>();
        for (unsigned i=0;i<config.members;++i) if (!missing.contains(i)) {
            md.push_back(std::make_shared<MemoryDevice>(metadata[i],scheduler));
            zd.push_back(std::make_shared<MemoryZonedDevice>(data[i],scheduler));
        }
    }
    std::shared_ptr<NativeArray> open(bool writable=true) {
        return std::make_shared<NativeArray>(Store::assemble(md,writable),zd);
    }
};
}
int main() {
    try {
        for (auto config:{RaidConfig{Layout::mirror,2},RaidConfig{Layout::raid5,3},RaidConfig{Layout::raid6,4}}) {
            Rig base(config);
            { auto array=std::make_shared<NativeArray>(Store::create(base.md,config,"replay"),base.zd,5,1024);
              array->create_volume("v",5); BlockVolume block(array,"v",64,true);
              block.write(0,Bytes(32*4096,31)); block.write(32,Bytes(32*4096,31)); }
            Rig control(base);
            { BlockVolume block(control.open(),"v"); block.write(16,Bytes(32*4096,41)); }
            // With a 1024-byte unit, both the one- and two-data-shard layouts
            // use 4096-byte tail slots. All metadata writes beyond these slots
            // belong to the newly allocated index arena, never the data zones.
            const auto arena=Store::media_size+6*2*4096;
            std::size_t point=0;
            for (;point<control.scheduler->trace.size();++point) {
                const auto& event=control.scheduler->trace[point]; auto pos=event.find(":write:");
                if (pos!=std::string::npos && std::stoull(event.substr(pos+7))>=arena) break;
            }
            check(point<control.scheduler->events,"map publication boundary found");
            Rig cut(base); bool interrupted=false;
            { BlockVolume block(cut.open(),"v"); cut.scheduler->plan=FaultPlan{point,Fault::crash_before,0};
              try { block.write(16,Bytes(32*4096,41)); } catch (const PowerCut&) { interrupted=true; } }
            check(interrupted,"interrupted before first map page write");
            std::vector<std::set<unsigned>> losses{{}};
            for (unsigned a=0;a<config.members;++a) { losses.push_back({a});
                if (config.parity()==2) for (unsigned b=a+1;b<config.members;++b) losses.push_back({a,b}); }
            for (const auto& missing:losses) {
                cut.restart(missing); BlockVolume block(cut.open(false),"v");
                check(!block.writable(),"read-only replay stays read-only");
                for (unsigned lba=0;lba<64;++lba)
                    check(block.read(lba,1)==Bytes(4096,lba>=16 && lba<48?41:31),"32-record replay and unaffected data survive member loss");
                check(cut.scheduler->events==0,"read-only recovery does not publish replay");
            }
            cut.restart();
            { BlockVolume block(cut.open(),"v"); check(block.writable(),"healthy recovery publishes replay"); block.write(63,Bytes(4096,53)); block.scrub(); }
            cut.restart();
            { BlockVolume block(cut.open(false),"v"); check(block.read(16,32)==Bytes(32*4096,41) && block.read(63,1)==Bytes(4096,53),"replayed map and subsequent write survive restart"); }
        }
        std::cout<<"PASS "<<checks<<" assertions: maximum 32-record handoff replay, all supported member losses, no read-only writes, continued durable writes\n";
    } catch (const std::exception& e) { std::cerr<<"FAIL after "<<checks<<" assertions: "<<e.what()<<'\n'; return 1; }
}
