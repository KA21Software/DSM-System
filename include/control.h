// Capa de petición/respuesta sobre el canal de control (clase 0x2_ reservas y nombres, 0x4_
// consultas, 0x5_ locks y barreras). El que llama envía y se duerme hasta que el listener
// recibe la respuesta (mismo seq, con F_IS_REPLY) o el destino se declara caído. Los
// manejadores del hilo listener nunca usan call(): responden, o guardan la petición y
// responden después (sección 4.4: el listener nunca espera, porque si se bloqueara nadie
// podría leer la respuesta que espera: sería un interbloqueo / deadlock).
//
// Las peticiones al propio nodo también van por la red, igual que hace el pager con su puerto
// de datos: un solo camino para destinos locales y remotos.
#pragma once
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "membership.h"
#include "network.h"

class ControlPlane {
public:
    struct Reply {
        Header h;
        std::vector<uint8_t> payload;
    };

    ControlPlane(Membership& membership, const Config& cfg) : ms_(membership), cfg_(cfg) {}

    // Conexión al puerto de control de un nodo, abierta al primer uso y reutilizada. nullptr si el
    // nodo es desconocido, está DEAD o LEFT, o no se puede alcanzar.
    std::shared_ptr<Connection> connection_to(node_id_t node);

    // Envía `h` (se completan src/dst/seq) y espera la respuesta. Devuelve el status de la
    // respuesta (0 o DSM_E*), DSM_ENODEDOWN si el destino no se alcanza o muere mientras tanto,
    // o DSM_ETIMEOUT. timeout_ms == 0 espera sin límite (locks, barreras).
    int call(node_id_t dst, Header h, const void* payload, size_t len, Reply& out, uint32_t timeout_ms);
    int send(node_id_t dst, Header h, const void* payload, size_t len);
    // A todos los nodos que no estén DEAD o LEFT, opcionalmente incluido este.
    void broadcast(Header h, const void* payload, size_t len, bool include_self);

    // Lado del listener: responde una petición por la conexión por la que llegó.
    void reply(const std::shared_ptr<Connection>& conn, const Header& req, kadp_type type, int status,
               const void* payload = nullptr, size_t len = 0);

    // Se llama por cada mensaje con F_IS_REPLY y por KADP_ERROR. False si ningún call() lo espera.
    bool on_reply(const Header& h, const uint8_t* payload);
    // Un nodo cayó: sus llamadas pendientes terminan con DSM_ENODEDOWN.
    void fail_pending_for(node_id_t node);

    Network& net() { return ms_.ctrl_net(); }

private:
    struct Pending {
        node_id_t dst;
        bool done = false;
        int status = 0;
        Header h;
        std::vector<uint8_t> payload;
    };

    Membership& ms_;
    const Config& cfg_;
    std::mutex conn_lock_;  // lock hoja: no se toma otro lock mientras se tiene este
    std::vector<std::shared_ptr<Connection>> conn_;
    std::atomic<uint32_t> seq_{1000000};  // rango aparte del de membresía, más fácil de leer en los logs

    // Variable de condición + mutex: el hilo que llama se duerme sin gastar CPU y el listener lo
    // despierta cuando llega su respuesta (patrón productor/consumidor).
    std::mutex pend_lock_;
    std::condition_variable pend_cv_;
    std::unordered_map<uint32_t, Pending> pending_;
};
