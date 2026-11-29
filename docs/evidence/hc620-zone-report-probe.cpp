#define main hc620_benchmark_main
#include "hc620-hardware-workload.cpp"
#undef main
#include <cstdarg>
#include <linux/blkzoned.h>
#include <sys/ioctl.h>

static unsigned one, batch;
static double report_seconds;
extern "C" int __real_ioctl(int, unsigned long, ...);
extern "C" int __wrap_ioctl(int fd, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    void* arg = va_arg(args, void*);
    va_end(args);
    if (request != BLKREPORTZONE) return __real_ioctl(fd, request, arg);
    auto count = static_cast<blk_zone_report*>(arg)->nr_zones;
    auto start = Clock::now();
    int rc = __real_ioctl(fd, request, arg);
    report_seconds += seconds(start);
    if (count == 1) ++one;
    else ++batch;
    return rc;
}
int main() {
    try {
        check(geteuid() == 0, "requires hardware harness");
        auto pool = pool_open(true);
        check(pool->name() == "hc620-balance", "unexpected fixture");
        BlockVolume vol(pool,"steady");
        auto data = vol.read(0,32);
        for (int i=0; i<2; ++i) {
            one = batch = 0;
            report_seconds = 0;
            auto start = Clock::now();
            check(vol.try_write(0,data), "at GC boundary");
            auto ms = seconds(start)*1000;
            std::cout << "rewrite128k sample=" << i+1 << " elapsed_ms=" << ms
                      << " report_ms=" << report_seconds*1000 << " batch_reports=" << batch
                      << " single_reports=" << one << std::endl;
            check(vol.read(0,32)==data, "probe oracle mismatch");
        }
        return 0;
    } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
