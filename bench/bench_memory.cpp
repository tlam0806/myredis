// How much memory does Store use per key?
//
// Loads N keys shaped like the ones redis-benchmark sends ("key:000000000042",
// value "xxx") and prints how much memory the process gained. Takes a few
// seconds, so a memory change can be checked without the 8-minute
// scripts/bench.py. Run the Release build:
//
//   ./build/release/myredis_bench_memory            # 1,000,000 keys
//   ./build/release/myredis_bench_memory 100000
//
// Three numbers (macOS), in MiB like scripts/bench.py and vmmap:
//  - malloc in use:  bytes in malloc blocks that are still allocated: small
//                    tables, and strings too long to fit inside std::string.
//  - outside malloc: OS footprint minus malloc in use. The arrays of large
//                    tables, which come straight from mmap, plus blocks that
//                    were freed but that malloc keeps for later. (malloc's
//                    statistics count neither, so this row is computed; use
//                    vmmap --summary to tell the two apart.)
//  - OS footprint:   what the OS charges the process, close to RSS.
// On Linux only the RSS is printed.

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string_view>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <malloc/malloc.h>
#elif defined(__linux__)
#include <fstream>
#include <unistd.h>
#endif

#include "store/store.hpp"

namespace {

struct Memory {
    double footprint = 0;  // bytes the OS charges the process
    double in_use = -1;    // bytes in live malloc blocks; -1 if unknown
};

Memory measure() {
    Memory m;
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info),
                  &count) == KERN_SUCCESS) {
        m.footprint = static_cast<double>(info.phys_footprint);
    }
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);  // nullptr: all malloc zones together
    m.in_use = static_cast<double>(stats.size_in_use);
#elif defined(__linux__)
    long total_pages = 0;
    long resident_pages = 0;
    std::ifstream statm("/proc/self/statm");
    statm >> total_pages >> resident_pages;
    m.footprint = static_cast<double>(resident_pages) * static_cast<double>(sysconf(_SC_PAGESIZE));
#endif
    return m;
}

void print_row(const char* name, double bytes, std::size_t keys) {
    std::printf("%-14s %9.1f %11.1f\n", name, bytes / (1024.0 * 1024.0),
                bytes / static_cast<double>(keys));
}

}  // namespace

int main(int argc, char** argv) {
    std::size_t keys = 1'000'000;
    if (argc > 1) keys = std::strtoull(argv[1], nullptr, 10);
    if (keys == 0) {
        std::fprintf(stderr, "usage: %s [number of keys > 0]\n", argv[0]);
        return 1;
    }

    const Memory before = measure();

    myredis::Store store;
    char key[32];
    for (std::size_t i = 0; i < keys; ++i) {
        const int len = std::snprintf(key, sizeof key, "key:%012zu", i);
        store.set(std::string_view(key, static_cast<std::size_t>(len)), "xxx");
    }

    const Memory after = measure();

    std::printf("Store with %zu keys (\"key:000000000042\", value \"xxx\"), size() = %zu\n\n",
                keys, store.size());
    std::printf("%-14s %9s %11s\n", "", "MiB", "bytes/key");
    const double footprint = after.footprint - before.footprint;
    if (after.in_use >= 0) {
        const double in_use = after.in_use - before.in_use;
        print_row("malloc in use", in_use, keys);
        print_row("outside malloc", footprint - in_use, keys);
        print_row("OS footprint", footprint, keys);
    } else {
        print_row("RSS", footprint, keys);
    }
    return 0;
}
