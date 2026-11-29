// Pruebas del Pager contra un "home" falso: fallos de lectura y escritura, fallos simultáneos de
// varios hilos, FETCH, INVALIDATE y errores.
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "memory.h"
#include "pager.h"

static int g_failed = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); g_failed++; } } while (0)

// El node_id 1 es "dueño" de todas las páginas que toca la prueba. Al mantenerlas fuera del
// rango del nodo 0, cada fallo tiene que pasar de verdad por send_page_request() y la red.
struct FakeHome {
    Network net;
    std::atomic<int> requests_seen{0};
    std::mutex mu;
    bool reply = true;  // false: ignora el PAGE_REQUEST para probar el timeout
    bool grant_write = false;
    uint32_t next_version = 1;

    int start() {
        net.set_handler(msg_class(PAGE_REQUEST), [this](const std::shared_ptr<Connection>& conn, const Header& h,
                                                          const uint8_t*) {
            requests_seen++;
            std::lock_guard<std::mutex> lk(mu);
            if (!reply) return;

            Header resp;
            resp.type = PAGE_DATA;
            resp.page_id = h.page_id;
            resp.page_version = next_version++;
            resp.flags = grant_write ? F_GRANT_M : 0;
            std::vector<uint8_t> data(4096, grant_write ? 0x4D : 0x53);  // 'M' o 'S', solo una marca
            net.send(conn, resp, data.data(), data.size());
        });
        int rc = net.listen(0);
        if (rc != DSM_OK) return rc;
        return net.start();
    }
};

int main() {
    Config cfg;  // por defecto: 8 nodos de 1 MiB, páginas de 4096 -> 256 páginas por nodo
    Memory mem;
    CHECK(mem.init(cfg) == DSM_OK);
    const page_id_t remote_page = mem.first_page_of(1);  // su home es el nodo 1
    const page_id_t remote_page2 = mem.first_page_of(1) + 1;  // otra página independiente

    FakeHome home;
    CHECK(home.start() == DSM_OK);

    Network my_net;
    CHECK(my_net.listen(0) == DSM_OK);
    CHECK(my_net.start() == DSM_OK);

    Pager pager(mem, my_net);
    pager.set_my_node_id(0);
    pager.set_request_timeout_ms(1000);
    pager.set_home_lookup([&](node_id_t id, std::string& ip, uint16_t& port) {
        if (id != 1) return false;
        ip = "127.0.0.1";
        port = home.net.listening_port();
        return true;
    });
    my_net.set_handler(msg_class(PAGE_DATA),
                        [&](const std::shared_ptr<Connection>& c, const Header& h, const uint8_t* p) {
                            pager.on_coherence_message(c, h, p);
                        });
    my_net.set_handler(msg_class(KADP_ERROR),
                        [&](const std::shared_ptr<Connection>& c, const Header& h, const uint8_t* p) {
                            pager.on_error(c, h, p);
                        });
    CHECK(pager.start() == DSM_OK);
    CHECK(pager.start() == DSM_EINVAL);  // solo un Pager puede instalar el manejador de SIGSEGV

    // Lectura simple: el fallo bloquea a este mismo hilo dentro del manejador hasta que llega el
    // PAGE_DATA e instala la página; luego la instrucción se reintenta.
    volatile char v = *reinterpret_cast<volatile char*>(mem.user_addr(remote_page));
    CHECK(v == 0x53);
    CHECK(mem.entry(remote_page).state == S);
    CHECK(home.requests_seen.load() == 1);

    // Releer no debe fallar otra vez (el estado ya es S) ni enviar un segundo PAGE_REQUEST.
    v = *reinterpret_cast<volatile char*>(mem.user_addr(remote_page));
    CHECK(home.requests_seen.load() == 1);

    // Un fallo de escritura sobre una página en S pide el upgrade; el home falso concede M.
    {
        std::lock_guard<std::mutex> lk(home.mu);
        home.grant_write = true;
    }
    *reinterpret_cast<volatile char*>(mem.user_addr(remote_page)) = 'x';
    CHECK(mem.entry(remote_page).state == M);
    CHECK(home.requests_seen.load() == 2);

    // Dos hilos que fallan a la vez sobre la MISMA página deben producir un solo PAGE_REQUEST
    // (sección 4.4).
    home.requests_seen = 0;
    std::atomic<int> done{0};
    auto touch = [&] {
        volatile char c = *reinterpret_cast<volatile char*>(mem.user_addr(remote_page2));
        (void)c;
        done++;
    };
    std::thread t1(touch), t2(touch);
    t1.join();
    t2.join();
    CHECK(done.load() == 2);
    CHECK(home.requests_seen.load() == 1);

    // FETCH: el home pide de vuelta una página que tenemos en M. Hay que contestar FETCH_REPLY con
    // los bytes actuales y bajar a S.
    {
        std::atomic<bool> got_fetch_reply{false};
        Header seen{};
        std::vector<uint8_t> seen_payload;
        std::mutex reply_mu;
        home.net.set_handler(msg_class(FETCH_REPLY),
                              [&](const std::shared_ptr<Connection>&, const Header& h, const uint8_t* p) {
                                  std::lock_guard<std::mutex> lk(reply_mu);
                                  seen = h;
                                  seen_payload.assign(p, p + h.payload_len);
                                  got_fetch_reply = true;
                              });

        // remote_page quedó en M por la escritura anterior; se finge que el home la necesita.
        auto home_to_me = home.net.connect_to("127.0.0.1", my_net.listening_port(), 1000);
        CHECK(home_to_me != nullptr);
        Header fetch;
        fetch.type = FETCH;
        fetch.page_id = remote_page;
        CHECK(home.net.send(home_to_me, fetch, nullptr, 0) == DSM_OK);

        bool arrived = false;
        for (int i = 0; i < 100 && !arrived; i++) {
            if (got_fetch_reply.load()) arrived = true;
            else std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(arrived);
        CHECK(mem.entry(remote_page).state == S);
        std::lock_guard<std::mutex> lk(reply_mu);
        CHECK(seen.page_id == remote_page && seen_payload.size() == 4096 && seen_payload[0] == 'x');
    }

    // INVALIDATE sobre una copia en S debe dejarla en I y contestar INVALIDATE_ACK.
    {
        std::atomic<bool> got_ack{false};
        home.net.set_handler(msg_class(INVALIDATE_ACK), [&](const std::shared_ptr<Connection>&, const Header& h,
                                                              const uint8_t*) {
            if (h.page_id == remote_page) got_ack = true;
        });
        auto home_to_me = home.net.connect_to("127.0.0.1", my_net.listening_port(), 1000);
        CHECK(home_to_me != nullptr);
        Header inv;
        inv.type = INVALIDATE;
        inv.page_id = remote_page;
        CHECK(home.net.send(home_to_me, inv, nullptr, 0) == DSM_OK);

        bool arrived = false;
        for (int i = 0; i < 100 && !arrived; i++) {
            if (got_ack.load()) arrived = true;
            else std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(arrived);
        CHECK(mem.entry(remote_page).state == I);
    }

    // Se detienen y desmapean `pager` y `mem` antes del fork. Si no, el hijo heredaría g_pager
    // apuntando al de este proceso, y el mapeo en base_address seguiría ocupado, así que
    // child_mem.init() fallaría por MAP_FIXED_NOREPLACE.
    pager.stop();
    mem.shutdown();

    // Un fallo que nunca recibe respuesta (aquí no hay ruta al home) debe terminar en
    // DSM_ETIMEOUT y abort(). Se hace en un hijo creado con fork, porque abort() mataría toda la
    // prueba; el hijo crea su propio Pager y Memory después del fork.
    pid_t pid = fork();
    if (pid == 0) {
        Config child_cfg;
        Memory child_mem;
        if (child_mem.init(child_cfg) != DSM_OK) _exit(2);
        Network child_net;
        if (child_net.listen(0) != DSM_OK || child_net.start() != DSM_OK) _exit(2);
        Pager child_pager(child_mem, child_net);
        child_pager.set_request_timeout_ms(200);  // corto: la prueba no debe colgarse
        child_pager.set_home_lookup([](node_id_t, std::string&, uint16_t&) { return false; });  // sin ruta
        if (child_pager.start() != DSM_OK) _exit(2);

        page_id_t p = child_mem.first_page_of(1);
        volatile char c = *reinterpret_cast<volatile char*>(child_mem.user_addr(p));  // debe hacer abort()
        (void)c;
        _exit(0);  // inalcanzable si funciona como se diseñó
    }
    int status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);

    // Un acceso fuera del espacio reservado debe seguir siendo un segfault normal: el proceso muere
    // con SIGSEGV y no con SIGABRT.
    pid = fork();
    if (pid == 0) {
        Config child_cfg;
        Memory child_mem;
        if (child_mem.init(child_cfg) != DSM_OK) _exit(2);
        Network child_net;
        if (child_net.listen(0) != DSM_OK || child_net.start() != DSM_OK) _exit(2);
        Pager child_pager(child_mem, child_net);
        if (child_pager.start() != DSM_OK) _exit(2);

        volatile char* bogus = reinterpret_cast<volatile char*>(0x123000);  // nunca está dentro de nuestro rango
        volatile char c = *bogus;
        (void)c;
        _exit(0);
    }
    status = 0;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);

    my_net.stop();
    home.net.stop();
    mem.shutdown();

    if (g_failed) { fprintf(stderr, "%d check(s) failed\n", g_failed); return 1; }
    puts("test_pager OK");
    return 0;
}
