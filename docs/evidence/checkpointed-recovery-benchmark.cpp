// Standalone, disposable regular-file benchmark; link against taushora_core.
#include "taushora/block_volume.hpp"
#include "taushora/file_zoned.hpp"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <unistd.h>
using namespace taushora;
int main() {
    char name[]="/tmp/taushora-recovery-benchmark-XXXXXX";
    auto directory=mkdtemp(name); require(directory,Errc::io,"mkdtemp failed");
    const std::filesystem::path root(directory);
    try {
        for (auto blocks:{65536ULL,1048577ULL}) for (bool checkpointed:{false,true}) {
            std::vector<std::string> paths;
            for (unsigned i=0;i<2;++i) paths.push_back((root/(std::to_string(blocks)+"-"+std::to_string(checkpointed)+"-"+std::to_string(i))).string());
            {
                std::vector<std::shared_ptr<Device>> metadata; std::vector<std::shared_ptr<ZonedDevice>> data;
                for (const auto& path:paths) {
                    auto member=FileZonedDevice::create(path,{512,4194304,2098176,0,0},12,96ULL*1024*1024);
                    metadata.push_back(member->metadata()); data.push_back(member);
                }
                auto array=std::make_shared<NativeArray>(Store::create(metadata,{Layout::mirror,2},"recovery-bench"),data,11,0);
                array->create_volume("block",11); BlockVolume block(array,"block",blocks,true,checkpointed);
                for (unsigned i=0;i<32;++i) block.write(0,Bytes(32*4096,static_cast<std::uint8_t>(i+1)));
                block.write(blocks-1,Bytes(4096,71)); block.flush();
            }
            for (unsigned repeat=0;repeat<3;++repeat) {
                using Clock=std::chrono::steady_clock;
                auto start=Clock::now(); auto members=open_zoned_files(paths,false);
                auto array=std::make_shared<NativeArray>(Store::assemble(members.metadata,false),members.data);
                auto native_done=Clock::now(); BlockVolume block(array,"block"); auto block_done=Clock::now();
                require(block.read(0,32)==Bytes(32*4096,32) && block.read(blocks-1,1)==Bytes(4096,71),Errc::corrupt,"benchmark data mismatch");
                auto ms=[](auto delta) { return std::chrono::duration<double,std::milli>(delta).count(); };
                std::cout<<"{\"format\":"<<(checkpointed?3:2)<<",\"blocks\":"<<blocks<<",\"repeat\":"<<repeat
                         <<",\"historical_records\":"<<block.recovery_stats().records_read
                         <<",\"native_open_ms\":"<<ms(native_done-start)<<",\"block_open_ms\":"<<ms(block_done-native_done)<<"}\n"<<std::flush;
            }
            for (const auto& path:paths) std::filesystem::remove(path);
        }
        std::filesystem::remove(root);
    } catch (...) { std::filesystem::remove_all(root); throw; }
}
