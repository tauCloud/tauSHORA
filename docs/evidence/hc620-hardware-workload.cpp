#include "taushora/linux_zoned.hpp"
#include "taushora/native_pool.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <sys/resource.h>
#include <unistd.h>
using namespace taushora;
using Clock = std::chrono::steady_clock;
using Paths = std::vector<std::string>;
using Array = std::shared_ptr<NativeArray>;
static const Paths disks = {"/dev/disk/by-id/wwn-0xREDACTED-HDD1","/dev/disk/by-id/wwn-0xREDACTED-HDD2",
    "/dev/disk/by-id/wwn-0xREDACTED-HDD3","/dev/disk/by-id/wwn-0xREDACTED-HDD4"};
void check(bool ok,const std::string& why) { if (!ok) throw std::runtime_error(why); }
Array assemble(const Paths& paths,const std::string& name,bool rw=true) {
    auto members=open_zoned_members(paths,rw);
    auto store=Store::assemble(members.metadata,rw);
    check(store.pool()==name,"unexpected array name");
    return std::make_shared<NativeArray>(std::move(store),std::move(members.data));
}
double seconds(Clock::time_point begin) {return std::chrono::duration<double>(Clock::now()-begin).count();}
struct Samples {
    std::vector<double> ms;
    void end(Clock::time_point begin) {ms.push_back(seconds(begin)*1000);}
    void emit(const std::string& phase,const std::string& operation) {
        check(!ms.empty(),"no samples for "+phase+"/"+operation);
        std::sort(ms.begin(),ms.end());
        auto q=[&](double p){return ms.at(static_cast<size_t>(std::ceil(p*ms.size()))-1);};
        std::cout<<"latency phase="<<phase<<" op="<<operation<<" n="<<ms.size()<<" p50_ms="<<q(.50)
                 <<" p95_ms="<<q(.95)<<" p99_ms="<<q(.99)<<" max_ms="<<ms.back()<<'\n';
    }
};
struct Probe {
    std::function<Bytes()> read;
    std::function<void()> append;
    Bytes expected;
    unsigned count=0;
    Samples reads,writes;
    void once() {
        auto start=Clock::now();
        if (count++%4==3) {append();writes.end(start);}
        else {auto value=read(); reads.end(start); check(value==expected,"foreground read mismatch");}
    }
    void finish(const std::string& phase) {
        reads.emit(phase,"read4k"); writes.emit(phase,"append4k"); count=0; reads.ms.clear(); writes.ms.clear();
    }
};
template<class Step> void background(const std::string& phase,Probe& probe,Step step) {
    std::atomic<bool> done=false;
    std::exception_ptr error;
    Samples times;
    auto begin=Clock::now();
    std::jthread worker([&](std::stop_token stop) {
        try {
            while (!stop.stop_requested()) {
                auto before=Clock::now(); bool last=step(); times.end(before);
                if (times.ms.size()%32==0) std::cout<<"job_progress phase="<<phase<<" steps="<<times.ms.size()<<'\n';
                if (last) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        } catch (...) {error=std::current_exception();}
        done=true;
    });
    while (!done.load()) {
        probe.once();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    worker.join(); if (error) std::rethrow_exception(error);
    std::cout<<"job phase="<<phase<<" elapsed_s="<<seconds(begin)<<" quantum_bytes=65536 worker_gap_ms=2 foreground_gap_ms=1\n";
    times.emit(phase,"maintenance_step"); probe.finish(phase);
}
Bytes raw_pattern(size_t size) {
    Bytes b(size);
    for(size_t i=0;i<size;++i) b[i]=static_cast<uint8_t>(i*31+(i/4096)*11+9);
    return b;
}
void rebuild(const std::string& layout) {
    const size_t width=layout=="mirror"?2:3;
    Paths current(disks.begin(),disks.begin()+width);
    const std::string name="hc620-hw2-"+layout;
    auto a=assemble(current,name);
    const auto probe_value=raw_pattern(4096);
    check(a->read_volume("raw",0,33)==raw_pattern(132*1024),"prior recovery fixture mismatch");
    Bytes seed(512*1024,0x52),hot(4096,0x6d);
    for(int i=0;i<4;i++) a->append_volume("raw",1,seed);
    std::vector<uint64_t> written;
    Probe probe{[&]{return a->read_volume("raw",0,1);},[&]{
        auto job=a->rebuild_status();
        auto zone=job && job->done.at(0)?0:3;
        written.push_back(a->append_volume("raw",zone,hot));
    },probe_value,0,{},{}};
    for(unsigned i=0;i<128;i++) probe.once();
    probe.finish(layout+"_idle");
    a.reset();
    Paths survivors(current.begin()+1,current.end());
    a=assemble(survivors,name);
    auto target=open_zoned_members(Paths{disks.at(width)},true);
    auto begin=Clock::now();
    a->begin_replacement({{0,{target.metadata.front(),target.data.front()}}});
    // Include enrollment in the separately reported foreground write gate.
    unsigned presteps=0;
    while (!a->writable()) {
        check(a->rebuild_status().has_value(),"rebuild ended before write gate opened");
        a->step_rebuild(65536); ++presteps;
    }
    std::cout<<"write_gate phase="<<layout<<"_rebuild elapsed_ms="<<seconds(begin)*1000<<" steps="<<presteps<<'\n';
    background(layout+"_rebuild",probe,[&]{return a->step_rebuild(65536);});
    check(a->redundancy_restored(),"redundancy missing");
    a.reset();target={};current[0]=disks.at(width);
    a=assemble(current,name,false);
    for(auto address:written) check(a->read_volume("raw",address,1)==hot,"foreground reassembly mismatch");
    auto src=a->report_volume("raw")[1].start;
    for(unsigned i=0;i<4;i++) check(a->read_volume("raw",src+128*i,128)==seed,"rebuilt data mismatch");
    a->scrub();
    std::cout<<"PASS "<<layout<<" rebuild full roster reassembly, seeded 2 MiB and "<<written.size()<<" durable foreground appends\n";
}
std::shared_ptr<NativePool> pool_open(bool writable) {
    return std::make_shared<NativePool>(std::vector<Array>{assemble({disks[0],disks[1]},"hc620-anchor",writable),
        assemble({disks[2],disks[3]},"hc620-second",writable)});
}
void balance() {
    auto a=assemble({disks[0],disks[1]},"hc620-anchor");
    auto b=assemble({disks[2],disks[3]},"hc620-second");
    auto p=NativePool::create(a,"hc620-balance");
    p->create_volume("move",4);p->create_volume("foreground",1);
    Bytes seed(512*1024,0x3a),hot(4096,0x93);
    for(unsigned z=0;z<4;z++) p->append("move",z,seed);
    p->append("foreground",0,seed);
    p->add_group(b);
    auto lease=p->acquire_volume("foreground",true);
    const Bytes expected(4096,0x3a);
    std::vector<uint64_t> written;
    Probe probe{[&]{return p->read("foreground",0,1);},[&]{written.push_back(p->append("foreground",0,hot,lease));},expected,0,{},{}};
    for(unsigned i=0;i<128;i++) probe.once();
    probe.finish("mirror_pool_idle");
    check(p->begin_balance(p->sequence()),"balance did not start");
    background("mirror_pool_balance",probe,[&]{return p->step_balance(65536);});
    auto extents=p->volumes().at("move").extents;
    auto moved=std::count_if(extents.begin(),extents.end(),[](auto x){return x.group==1;});
    check(moved>0 && !p->balance_status(),"balance did not move an extent");
    lease.reset();p.reset();a.reset();b.reset();
    auto reopened=pool_open(false);
    for(auto z:reopened->report_volume("move")) check(reopened->read("move",z.start,128)==seed,"moved data mismatch");
    for(auto address:written) check(reopened->read("foreground",address,1)==hot,"pool foreground mismatch");
    reopened->scrub();
    std::cout<<"PASS two-group mirror balance moved_extents="<<moved<<" extent_payload_bytes="<<seed.size()
             <<" verified_appends="<<written.size()<<" HDD-only reopen and scrub\n";
}
Bytes content(uint64_t lba,uint64_t version) {
    Bytes bytes(4096);
    uint64_t x=(lba+1)*0x9e3779b97f4a7c15ULL ^ version;
    for(size_t i=0;i<bytes.size();i+=8) {
        x^=x>>12;x^=x<<25;x^=x>>27;
        auto word=x*2685821657736338717ULL;
        for(unsigned j=0;j<8;j++) bytes[i+j]=static_cast<uint8_t>(word>>(j*8));
    }
    return bytes;
}
void steady() {
    auto pool=pool_open(true);check(pool->name()=="hc620-balance","unexpected pool");
    pool->create_volume("steady",4);
    auto zones=pool->report_volume("steady");
    check(zones.size()==4 && pool->block_size("steady")==4096,"wrong test geometry");
    // Mirror 4Kn: 1 header zone, 1 GC reserve, two data zones, 2 sectors
    // per record and the translator's 50% reserve in its advertised capacity.
    uint64_t blocks=(zones.size()-2)*(zones[0].capacity/2)/2;
    uint64_t occupied=blocks*95/100/32*32;
    check(occupied>=64 && occupied<blocks,"invalid test volume size");
    std::cout<<"nearfull logical_blocks="<<blocks<<" occupied_blocks="<<occupied
             <<" physical_zone_bytes="<<zones[0].capacity*4096<<" volume_zones=4 cache=none qd=1\n";
    auto volume=std::make_unique<BlockVolume>(pool,"steady",blocks,true,true);
    std::vector<uint64_t> oracle(blocks);
    uint64_t version=0,requests=0,read_count=0,reclaimed=0,copies=0;
    auto write=[&](uint64_t lba) {
        Bytes batch; batch.reserve(32*4096); ++version;
        for(unsigned i=0;i<32;i++) {
            auto data=content(lba+i,version);batch.insert(batch.end(),data.begin(),data.end());
        }
        while(!volume->try_write(lba,batch)) {
            auto gc=volume->step_gc(256,1); reclaimed+=gc.reclaimed;copies+=gc.copied;
        }
        std::fill_n(oracle.begin()+lba,32,version);
    };
    for(uint64_t pos=0;pos<occupied;pos+=32) {
        write(pos);
        if(pos%4096==0) std::cout<<"prefill logical_blocks="<<pos+32<<'/'<<occupied<<'\n';
    }
    volume->flush();
    uint64_t head=0,rng=87131;
    auto rewrite=[&] {write(head);head=(head+32)%occupied;};
    while(!reclaimed) {
        rewrite();++requests;
        if(requests%128==0) std::cout<<"warmup rewrites_128k="<<requests<<" reclaimed="<<reclaimed<<'\n';
        check(requests<=4*blocks/32,"warmup failed to reclaim");
    }
    std::cout<<"warmup complete rewrites_128k="<<requests<<" reclaimed="<<reclaimed<<'\n';
    const auto initial_reclaims=reclaimed,initial_copies=copies;
    auto start=Clock::now(); Samples reads,writes;
    uint64_t windows=0;
    do {
        auto tick=Clock::now();auto old=reclaimed;
        for(unsigned i=0;i<128;i++) {
            auto op=Clock::now();rewrite();writes.end(op);
            if (i%3==2) {
                rng^=rng<<13;rng^=rng>>7;rng^=rng<<17;auto lba=rng%occupied;
                op=Clock::now();auto data=volume->read(lba,1);reads.end(op);
                check(data==content(lba,oracle[lba]),"timed random read mismatch");++read_count;
            }
        }
        volume->flush();auto elapsed=seconds(tick);++windows;
        std::cout<<"steady_window="<<windows<<" writes_128k=128 reads_4k=42 seconds="<<elapsed
                 <<" write_MiB_s="<<16/elapsed<<" reclaimed="<<reclaimed-old<<'\n';
        check(windows<=32,"no measured reclamation within window limit");
    } while (windows<3 || reclaimed==initial_reclaims);
    auto elapsed=seconds(start);
    std::cout<<"steady_result seconds="<<elapsed<<" windows="<<windows<<" write_MiB_s="<<windows*16/elapsed
             <<" total_iops="<<(windows*128+read_count)/elapsed<<" gc_reclaimed="<<reclaimed-initial_reclaims
             <<" gc_copies="<<copies-initial_copies<<'\n';
    reads.emit("nearfull","read4k");writes.emit("nearfull","rewrite128k");
    auto stats=volume->map_stats().value();check(stats.cached_pages<=64,"mapping cache exceeds limit");
    volume.reset();pool.reset();pool=pool_open(false);volume=std::make_unique<BlockVolume>(pool,"steady");
    check(volume->recovery_stats().records_read==0,"unclean restart replay");
    for(uint64_t pos=0;pos<blocks;pos+=32) {
        auto n=static_cast<unsigned>(std::min<uint64_t>(32,blocks-pos)); auto data=volume->read(pos,n);
        for(unsigned j=0;j<n;j++) {
            Bytes expected=oracle[pos+j]?content(pos+j,oracle[pos+j]):Bytes(4096);
            check(std::equal(expected.begin(),expected.end(),data.begin()+j*4096),"near-full reopen oracle mismatch");
        }
        if(pos%4096==0) std::cout<<"verified logical_blocks="<<pos+n<<'/'<<blocks<<'\n';
    }
    std::cout<<"PASS near-full full logical address space verified after HDD-only reopen, cached_map_pages="
             <<stats.cached_pages<<" recovery_records=0\n";
}
int main(int argc,char** argv) {
    try {
        std::cout<<std::unitbuf<<std::fixed;
        check(argc==2 && geteuid()==0,"run through the authorized HC620 harness");
        std::string mode=argv[1];
        if(mode=="mirror" || mode=="raid5") rebuild(mode);
        else if(mode=="balance") balance();
        else if(mode=="steady") steady();
        else throw std::invalid_argument("unknown benchmark phase");
        return 0;
    } catch(const std::exception& error) {std::cerr<<"hardware benchmark: "<<error.what()<<'\n';return 1;}
}
