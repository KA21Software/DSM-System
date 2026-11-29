// Pruebas de membresía con varios nodos dentro de un mismo proceso: fundar, unirse, heartbeat,
// sospecha de caída y rechazos.
#include <chrono>
#include <cstdio>
#include <thread>

#include "log.h"
#include "membership.h"

static int g_failed = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); g_failed++; } } while (0)

// Valores pequeños y rápidos para no esperar intervalos reales: dos nodos en 127.0.0.1, máximo
// 2 por host para que la búsqueda de slots sea corta.
static Config test_config() {
    Config cfg;
    cfg.hosts = {"127.0.0.1"};
    cfg.max_nodes = 4;
    cfg.max_nodes_per_host = 2;
    cfg.port_base = 29100;  // fuera del rango 28100-28199 asignado al laboratorio
    cfg.port_stride = 10;
    cfg.connect_timeout_ms = 300;
    cfg.request_timeout_ms = 600;
    cfg.hb_interval_ms = 80;
    cfg.hb_suspect_after = 2;
    cfg.hb_dead_after = 3;
    return cfg;
}

int main() {
    log_init("./logs", "DEBUG", "test_membership");  // ./logs ya está en .gitignore
    Config cfg = test_config();

    // El nodo A arranca solo: nadie contesta su sondeo, así que funda el clúster con id 0.
    Membership a(cfg);
    CHECK(a.join() == DSM_OK);
    CHECK(a.my_id() == 0 && a.slot() == 0 && a.is_coordinator());
    CHECK(a.snapshot().size() == 1);

    // El nodo B arranca después: los puertos del slot 0 están ocupados, cae en el slot 1, encuentra
    // a A y entra como id 1. join() corre en su propio hilo porque se bloquea en el sondeo.
    Membership b(cfg);
    int b_rc = DSM_ETIMEOUT;
    std::thread b_join([&] { b_rc = b.join(); });
    b_join.join();

    CHECK(b_rc == DSM_OK);
    CHECK(b.my_id() == 1 && b.slot() == 1 && !b.is_coordinator());
    CHECK(b.snapshot().size() == 2);

    // La tabla de A debe haber incorporado a B por el NODE_ANNOUNCE.
    bool a_sees_b = false;
    for (int i = 0; i < 50 && !a_sees_b; i++) {
        if (a.snapshot().size() == 2) a_sees_b = true;
        else std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(a_sees_b);
    NodeInfo b_from_a{};
    CHECK(a.node_info(1, b_from_a) && b_from_a.slot == 1);

    // Heartbeat en la práctica: last_hb_ms sigue avanzando solo en cada lado.
    NodeInfo before{};
    CHECK(a.node_info(1, before));
    std::this_thread::sleep_for(std::chrono::milliseconds(cfg.hb_interval_ms * 3));
    NodeInfo after{};
    CHECK(a.node_info(1, after));
    CHECK(after.last_hb_ms > before.last_hb_ms);
    CHECK(after.state == ALIVE && after.missed_hb == 0);

    // B se calla (simula una caída, no un LEAVE): A debe notarlo por latidos perdidos y marcarlo
    // SUSPECT, como describe la sección 7.3.
    b.stop();
    bool suspected = false;
    for (int i = 0; i < 100 && !suspected; i++) {
        NodeInfo n{};
        if (a.node_info(1, n) && n.state == SUSPECT) suspected = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(suspected);

    // Un config_hash distinto (aquí otro page_size) se rechaza de inmediato, sin timeout: el
    // coordinador existe y contesta que no.
    Config bad_cfg = test_config();
    bad_cfg.page_size = 8192;
    Membership c(bad_cfg);
    auto start = std::chrono::steady_clock::now();
    int c_rc = DSM_OK;
    std::thread c_join([&] { c_rc = c.join(); });
    c_join.join();
    auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(c_rc == DSM_ECONFIG);
    CHECK(elapsed < std::chrono::milliseconds(cfg.request_timeout_ms * 2));

    // Un clúster lleno debe rechazar el JOIN con DSM_EFULL. Necesita su propio clúster (mismo
    // config_hash en ambos lados) y su propio rango de puertos para no chocar con A/B.
    Config full_cfg = test_config();
    full_cfg.max_nodes = 1;
    full_cfg.port_base = 29200;
    Membership e(full_cfg);
    CHECK(e.join() == DSM_OK && e.snapshot().size() == 1);  // lo funda y usa el único id que hay

    Membership d(full_cfg);
    int d_rc = DSM_OK;
    std::thread d_join([&] { d_rc = d.join(); });
    d_join.join();
    CHECK(d_rc == DSM_EFULL);

    a.stop();
    c.stop();
    d.stop();
    e.stop();

    if (g_failed) { fprintf(stderr, "%d check(s) failed\n", g_failed); return 1; }
    puts("test_membership OK");
    return 0;
}
