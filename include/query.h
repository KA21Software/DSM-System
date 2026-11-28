// Estadísticas y consola (secciones 9.6 y 10). Responde los pedidos STATS, PAGE_TABLE y ALLOCS
// de otros nodos, junta sus respuestas para los comandos de consola y corre el hilo de consola.
// Las consultas son llamadas normales del plano de control, así un nodo caído simplemente
// aparece como inalcanzable.
#pragma once
#include <atomic>
#include <functional>
#include <string>
#include <thread>

#include "alloc.h"
#include "config.h"
#include "control.h"
#include "directory.h"
#include "dsm.h"
#include "membership.h"
#include "memory.h"
#include "names.h"

class Query {
public:
    Query(const Config& cfg, Memory& mem, Membership& ms, Network& data_net, Directory& dir, Allocator& alloc,
          Names& names, ControlPlane& cp)
        : cfg_(cfg), mem_(mem), ms_(ms), data_net_(data_net), dir_(dir), alloc_(alloc), names_(names), cp_(cp) {}
    ~Query() { stop_console(); }

    // Listener de control: STATS_REQUEST, PAGE_TABLE_REQUEST, ALLOCS_REQUEST.
    void on_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);

    void local_stats(dsm_stats_t& out);
    int node_stats(node_id_t node, dsm_stats_t& out);
    int global_stats(dsm_stats_t& out);

    // Ejecuta un comando de consola y devuelve su salida. El comando quit activa `quit`.
    std::string run_command(const std::string& line, bool& quit);

    // Lee comandos de stdin hasta EOF o quit, en un hilo aparte para no bloquear a la aplicación.
    // `on_quit` termina el nodo.
    void start_console(std::function<void()> on_quit);
    void stop_console();

private:
    struct PageRow {
        uint32_t page, version, alloc_id, alloc_order;
        uint8_t local_state;  // page_state_t en el nodo que respondió
        uint8_t dir_state;  // dir_state_t, o kNoDir
        uint8_t busy, lost;
        uint16_t owner;
        uint64_t copyset;
    };
    static constexpr uint8_t kNoDir = 0xFF;

    std::vector<PageRow> collect_pages(uint32_t first, uint32_t count, bool everything);
    int remote_pages(node_id_t node, uint32_t first, uint32_t count, bool everything, std::vector<PageRow>& out);
    std::string cmd_nodes();
    std::string cmd_stats(const std::string& arg);
    std::string cmd_pages_local();
    std::string cmd_pages_global();
    std::string cmd_page(const std::string& arg);
    std::string cmd_allocs();
    std::string cmd_names();
    void console_loop();

    const Config& cfg_;
    Memory& mem_;
    Membership& ms_;
    Network& data_net_;
    Directory& dir_;
    Allocator& alloc_;
    Names& names_;
    ControlPlane& cp_;

    std::thread console_;
    std::atomic<bool> console_running_{false};
    std::function<void()> on_quit_;
};
