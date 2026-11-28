// Paginación por demanda: el manejador de SIGSEGV, la cola preasignada de fallos y el hilo
// pager que convierte un fallo en un PAGE_REQUEST y luego en una página resuelta (sección 3.7).
// Es como el manejador de fallos de página de un SO, pero en espacio de usuario y trayendo la
// página desde otro nodo en vez del disco.
//
// Este módulo solo actúa como solicitante o dueño de una copia. Siempre pregunta al home de la
// página por la red, aunque el home sea este mismo nodo; el estado del directorio lo decide
// directory.cpp. PAGE_REQUEST y FETCH_REPLY (mensajes del lado home) se atienden allí: un
// manejador combinado de clase 1 (en dsm.cpp) reparte entre ambos módulos, porque Network
// guarda un manejador por clase y no por tipo.
#pragma once
#include <semaphore.h>
#include <signal.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kadp_structs.h"
#include "kadp_types.h"
#include "memory.h"
#include "network.h"

class Pager {
public:
    static constexpr int kQueueSize = 64;  // sección 5.4: FaultSlot[64], preasignado

    // node_id -> (ip, puerto de datos) del home de una página. False si no se conoce; la tabla de
    // nodos es de membresía, así que la aporta quien conecta los módulos.
    using HomeLookup = std::function<bool(node_id_t home, std::string& ip, uint16_t& port)>;

    Pager(Memory& mem, Network& data_net);
    ~Pager();
    Pager(const Pager&) = delete;
    Pager& operator=(const Pager&) = delete;

    void set_my_node_id(node_id_t id) { my_node_id_ = id; }
    void set_home_lookup(HomeLookup fn) { home_lookup_ = std::move(fn); }
    void set_request_timeout_ms(uint32_t ms) { request_timeout_ms_ = ms; }

    // Un nodo salió o murió: toda página cuyo home era queda LOST aquí (se descarta la copia local
    // y se despierta a los esperadores con DSM_ENODEDOWN), así un acceso posterior termina la
    // aplicación con un mensaje claro en vez de esperar un timeout (sección 7.4).
    void on_node_down(node_id_t node);

    // Instala el manejador de SIGSEGV y arranca el hilo pager. Solo puede haber un Pager activo
    // por proceso, porque sigaction() es global al proceso. DSM_EINVAL si ya hay uno o si fallan
    // sigaction()/sem_init().
    int start();
    void stop();

    // Manejador de PAGE_DATA, UPGRADE_ACK, INVALIDATE, FETCH y FETCH_INVALIDATE: la clase 1 menos
    // PAGE_REQUEST y FETCH_REPLY, que contesta directory.cpp. Se registra en la clase 1 de data_net.
    void on_coherence_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    // Manejador de la clase 0xF: un PAGE_REQUEST rechazado. Se identifica por page_id, no por seq
    // (ver el comentario de on_error en pager.cpp).
    void on_error(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);

    // Solo lo llama el manejador de SIGSEGV instalado (segv_trampoline). Es público porque un
    // manejador de señales es una función libre sin acceso a miembros privados, no para que la
    // aplicación lo use.
    void handle_segv(int sig, siginfo_t* info, void* ucontext);

private:
    int acquire_fault_slot();  // async-signal-safe: solo CAS sobre faults_[*].in_use
    void pager_thread_loop();
    void handle_fault(int slot);
    void resolve_slot(int slot, int status);
    void unlink_waiter(PageEntry& entry, uint16_t slot);
    void sweep_timeouts();
    bool send_page_request(node_id_t home, page_id_t page, access_t access);
    void fail_page(page_id_t page, int status);
    void complete_grant(page_id_t page, version_t version, page_state_t granted, const uint8_t* data);
    void on_page_data(const Header& h, const uint8_t* payload);
    void on_upgrade_ack(const Header& h);
    void on_invalidate(const std::shared_ptr<Connection>& conn, const Header& h);
    void on_fetch(const std::shared_ptr<Connection>& conn, const Header& h, bool invalidate);
    std::shared_ptr<Connection> data_connection(node_id_t home);

    Memory& mem_;
    Network& data_net_;
    node_id_t my_node_id_ = NODE_NONE;
    uint32_t request_timeout_ms_ = 3000;
    HomeLookup home_lookup_;

    FaultSlot faults_[kQueueSize];
    std::atomic<uint8_t> dispatched_[kQueueSize]{};  // ¿ya la tomó el hilo pager?
    uint64_t fault_started_ms_[kQueueSize] = {};  // solo el hilo pager, no necesita atómicos
    uint64_t fault_started_us_[kQueueSize] = {};  // igual pero más fino: alimenta la estadística de latencia
    sem_t pager_sem_{};  // despierta al hilo pager cuando hay fallos

    std::mutex conn_lock_;
    std::vector<std::shared_ptr<Connection>> data_conn_;  // enlace de datos por nodo

    struct sigaction prev_sigaction_{};  // acción anterior de SIGSEGV, para restaurarla
    std::thread thread_;  // el hilo pager
    std::atomic<bool> running_{false};
};
