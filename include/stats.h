// Contadores globales del proceso para dsm_stats_t (sección 9.2). Hay un nodo por proceso, así
// que basta una instancia. Cada campo es un atómico que cualquier hilo incrementa; "relaxed"
// porque solo importa que no se pierdan sumas, no el orden respecto a otras operaciones.
#pragma once
#include <atomic>
#include <cstdint>

struct Counters {
    std::atomic<uint64_t> faults_read{0}, faults_write{0};
    std::atomic<uint64_t> pages_sent{0}, pages_received{0};
    std::atomic<uint64_t> invalidations_sent{0}, invalidations_received{0};
    std::atomic<uint64_t> fault_us_total{0}, fault_count{0}, fault_us_max{0};

    void add(std::atomic<uint64_t>& c, uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }
    void note_fault_latency(uint64_t us) {
        add(fault_us_total, us);
        add(fault_count);
        uint64_t m = fault_us_max.load(std::memory_order_relaxed);
        // Máximo sin lock: si otro hilo cambió el valor, compare_exchange falla, relee y reintenta.
        while (us > m && !fault_us_max.compare_exchange_weak(m, us, std::memory_order_relaxed)) {}
    }
};

Counters& counters();
