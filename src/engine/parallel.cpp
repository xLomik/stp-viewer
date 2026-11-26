#include "parallel.h"

namespace stp {
namespace {
std::atomic<int> g_loadThreads(0);
}  // namespace

void setLoadThreads(int threads) { g_loadThreads.store(std::max(0, threads)); }

int loadThreads() {
    const int requested = g_loadThreads.load();
    if (requested > 0) return std::min(requested, 64);
    const unsigned hardware = std::thread::hardware_concurrency();
    return hardware == 0 ? 2 : static_cast<int>(std::min(hardware, 64u));
}

}  // namespace stp
