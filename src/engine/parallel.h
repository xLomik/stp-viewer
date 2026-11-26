// Hilos para cargar modelos. Al abrir un archivo se usan todos los nucleos;
// al terminar no queda ningun hilo vivo.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

namespace stp {

// Hilos que puede usar una carga. 0 (por defecto) = todos los nucleos.
void setLoadThreads(int threads);
int loadThreads();

// Avance de una carga en milesimas, para mostrarlo mientras se espera. Lo
// escriben los hilos que cargan; lo lee la ventana. Solo avanza.
struct LoadProgress {
    std::atomic<int> permille{0};
    void report(int value) {
        int seen = permille.load();
        while (value > seen && !permille.compare_exchange_weak(seen, value)) {
        }
    }
};

// Mientras vive, las cargas que haga este hilo informan su avance a progress.
class LoadProgressScope {
public:
    explicit LoadProgressScope(LoadProgress* progress);
    ~LoadProgressScope();
    LoadProgressScope(const LoadProgressScope&) = delete;
    LoadProgressScope& operator=(const LoadProgressScope&) = delete;

private:
    LoadProgress* m_previous;
};
LoadProgress* currentLoadProgress();

// Reparte [0, count) en bloques contiguos entre hasta `threads` hilos (el que
// llama hace uno). body(begin, end, worker) con worker en [0, hilos).
template <typename Fn>
void parallelRanges(std::size_t count, int threads, Fn body) {
    const std::size_t workers = std::max<std::size_t>(1, std::min<std::size_t>(threads, count));
    if (workers <= 1) {
        body(std::size_t(0), count, 0);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    for (std::size_t w = 1; w < workers; ++w) {
        const std::size_t begin = count * w / workers;
        const std::size_t end = count * (w + 1) / workers;
        pool.emplace_back([&body, begin, end, w]() { body(begin, end, static_cast<int>(w)); });
    }
    body(std::size_t(0), count / workers, 0);
    for (std::thread& t : pool) t.join();
}

// Toma trabajos de una cola compartida: sirve cuando los trabajos cuestan muy
// distinto (piezas grandes y chicas). body(index, worker).
template <typename Fn>
void parallelQueue(std::size_t count, int threads, Fn body) {
    const std::size_t workers = std::max<std::size_t>(1, std::min<std::size_t>(threads, count));
    std::atomic<std::size_t> next(0);
    auto run = [&](int worker) {
        for (;;) {
            const std::size_t i = next.fetch_add(1);
            if (i >= count) return;
            body(i, worker);
        }
    };
    if (workers <= 1) {
        run(0);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    for (std::size_t w = 1; w < workers; ++w) pool.emplace_back(run, static_cast<int>(w));
    run(0);
    for (std::thread& t : pool) t.join();
}

}  // namespace stp
