// Membresía del clúster (sección 7): buscar un slot libre, unirse o fundar el clúster, la tabla
// de nodos replicada, el heartbeat (latido periódico para detectar caídas) y el final oficial
// de un nodo: LEAVE si sale limpio, NODE_DEAD difundido por el coordinador cuando el heartbeat
// se rinde. Cada nodo que se entera ejecuta el "down handler" una sola vez; así limpian el
// directorio, el pager, los locks y las barreras.
//
// Sigue habiendo una desviación de la sección 7.1: un JOIN a un no coordinador se rechaza, no
// se reenvía; el que entra recorre hosts x slots hasta dar con el coordinador.
#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

#include "config.h"
#include "kadp_structs.h"
#include "kadp_types.h"
#include "network.h"

// Puertos de este nodo en un slot (sección 2.4): port = port_base + port_stride * slot +
// offset, con offsets 0 datos, 1 control, 2 heartbeat, 3 web.
struct NodePorts {
    uint16_t data, ctrl, hb, web;
};
NodePorts node_ports(const Config& cfg, uint8_t slot);

class Membership {
public:
    explicit Membership(const Config& cfg) : cfg_(cfg) {}
    ~Membership() { stop(); }
    Membership(const Membership&) = delete;
    Membership& operator=(const Membership&) = delete;

    // Abre los puertos de control y heartbeat (probando slot 0, 1, 2... como dice la sección 7.1)
    // y luego se une a un clúster existente o funda uno. Con DSM_OK, my_id() y slot() son válidos,
    // la tabla tiene al menos este nodo y el heartbeat corre.
    // DSM_ECONFIG: un coordinador nos rechazó (config_hash distinto). DSM_EFULL: ya se usaron
    // todos los id. DSM_ENET: todos los puertos de los slots están ocupados.
    int join();
    void stop();

    // Avisa a los demás que este nodo se va (LEAVE). Luego el que llama lo desmonta.
    void leave();

    node_id_t my_id() const { return my_id_; }
    uint8_t slot() const { return slot_; }
    // Coordinador = el nodo de menor id que no esté DEAD ni LEFT (sección 7.2). Un nodo SUSPECT
    // conserva el rol: pasarlo por un latido perdido lo haría ir y venir.
    bool is_coordinator() const;
    node_id_t coordinator_id() const;  // NODE_NONE si no hay

    // El listener de control vive aquí porque JOIN es lo primero que atiende; el plano de control
    // (reservas, nombres, consultas, locks) registra sus clases en él.
    Network& ctrl_net() { return ctrl_net_; }

    // Conexiones que hace dsm.cpp antes de join(); membresía no conoce a los otros módulos.
    using DownHandler = std::function<void(node_id_t node, bool left)>;
    using SendFn = std::function<int(node_id_t dst, Header h, const void* payload, size_t len)>;
    void set_down_handler(DownHandler fn) { down_handler_ = std::move(fn); }
    void set_send_fn(SendFn fn) { send_fn_ = std::move(fn); }
    // Se le ofrece cada KADP_ERROR / respuesta del canal de control antes de que membresía la mire;
    // true significa que era de un call() de otro y ya se consumió.
    void set_reply_hook(std::function<bool(const Header&, const uint8_t*)> fn) { reply_hook_ = std::move(fn); }
    uint64_t bytes_sent() const { return ctrl_net_.bytes_sent() + hb_net_.bytes_sent(); }
    uint64_t bytes_received() const { return ctrl_net_.bytes_received() + hb_net_.bytes_received(); }
    void set_free_pages_fn(std::function<uint32_t()> fn) { free_pages_fn_ = std::move(fn); }
    // Tabla de nombres que viaja en el JOIN_ACK: export llena los datos y devuelve cuántas
    // entradas; import recibe los mismos bytes en el nodo que entra.
    void set_names_hooks(std::function<uint16_t(std::vector<uint8_t>&)> exp,
                         std::function<void(const uint8_t*, size_t, uint16_t)> imp) {
        names_export_ = std::move(exp);
        names_import_ = std::move(imp);
    }

    // Marca un nodo DEAD o LEFT (una vez) y ejecuta el down handler. La usan el hilo de heartbeat,
    // NODE_DEAD / LEAVE y las pruebas.
    void mark_down(node_id_t id, node_state_t how);

    // Para las consultas de consola/HTML y para los módulos que necesitan la dirección y el puerto
    // de datos de otro nodo.
    bool node_info(node_id_t id, NodeInfo& out) const;
    std::vector<NodeInfo> snapshot() const;

private:
    bool bind_slot();
    bool found_cluster();
    int join_existing();  // DSM_OK, DSM_ENODEDOWN (nadie contestó: fundar) o un rechazo
    void send_heartbeats();
    void check_missed_heartbeats();
    void heartbeat_loop();

    void on_ctrl_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    void on_ctrl_error(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    void on_heartbeat(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    void handle_join(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    void handle_join_ack(const Header& h, const uint8_t* payload);
    void handle_node_announce(const Header& h, const uint8_t* payload);
    void handle_node_dead(const Header& h, const uint8_t* payload);
    void handle_leave(const Header& h);
    void send_to_others(Header h, const void* payload, size_t len, node_id_t skip);
    void announce_dead(node_id_t id);

    node_id_t add_node_locked(const NodeInfo& info);  // el que llama tiene nodes_lock_ en modo exclusivo

    const Config& cfg_;
    uint8_t slot_ = 0;
    uint32_t local_ipv4_ = 0;  // orden de bytes del host; lo fija bind_slot()
    node_id_t my_id_ = NODE_NONE;
    std::atomic<uint32_t> seq_{1};

    Network ctrl_net_, hb_net_;

    // shared_mutex = lock de lectores/escritores: muchos hilos leen la tabla a la vez, pero para
    // modificarla se necesita acceso exclusivo.
    mutable std::shared_mutex nodes_lock_;
    std::vector<NodeInfo> nodes_;  // índice == node_id, tamaño == nodos conocidos
    std::vector<std::shared_ptr<Connection>> ctrl_conn_;  // enlace del coordinador con cada nodo que entró
    std::vector<std::shared_ptr<Connection>> hb_conn_;  // enlace de heartbeat por nodo, no se replica

    // Empareja por seq la respuesta de nuestro JOIN pendiente; un nodo solo tiene uno en vuelo
    // (el suyo), así que basta una casilla (sin mapa). Se espera con una variable de condición.
    std::mutex join_wait_lock_;
    std::condition_variable join_wait_cv_;
    bool join_wait_pending_ = false;
    uint32_t join_wait_seq_ = 0;
    int join_wait_status_ = DSM_ETIMEOUT;
    node_id_t join_wait_id_ = NODE_NONE;
    std::vector<NodeInfo> join_wait_table_;
    std::vector<uint8_t> join_wait_names_;
    uint16_t join_wait_n_names_ = 0;

    std::function<bool(const Header&, const uint8_t*)> reply_hook_;
    DownHandler down_handler_;
    SendFn send_fn_;
    std::function<uint32_t()> free_pages_fn_;
    std::function<uint16_t(std::vector<uint8_t>&)> names_export_;
    std::function<void(const uint8_t*, size_t, uint16_t)> names_import_;

    std::thread hb_thread_;  // hilo dedicado a enviar y vigilar latidos
    std::atomic<bool> running_{false};  // atómico: bandera para pedirle al hilo que termine
};
