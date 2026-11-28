// Locks y barreras distribuidos (secciones 6.6 y 9.5). El coordinador guarda el estado en
// memoria: para cada lock el dueño y una cola FIFO de nodos esperando; para cada barrera los
// nodos que ya llegaron. Quien espera duerme en ControlPlane::call(); el listener del
// coordinador contesta después (LOCK_GRANT / BARRIER_RELEASE) desde el manejador que lo libere,
// y él nunca espera. Es la misma idea de un mutex o una barrera de SO, hecha con mensajes.
//
// Si un nodo muere, el coordinador libera sus locks (pasan al siguiente en la cola) y hace
// fallar toda barrera en curso con DSM_ENODEDOWN, porque ya no podría completarse. Si muere el
// coordinador, sus tablas se pierden (sección 12.2).
#pragma once
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

#include "config.h"
#include "control.h"
#include "membership.h"

class Sync {
public:
    Sync(ControlPlane& cp, Membership& ms, const Config& cfg) : cp_(cp), ms_(ms), cfg_(cfg) {}

    int lock(uint32_t lock_id);
    int unlock(uint32_t lock_id);
    int barrier(uint32_t barrier_id, uint16_t n_participants);

    // Lado coordinador, en el listener de control: LOCK_ACQUIRE, LOCK_RELEASE, BARRIER_ENTER.
    void on_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    // Un nodo salió o murió.
    void on_node_down(node_id_t node);

private:
    struct Waiter {
        node_id_t node;
        std::shared_ptr<Connection> conn;
        Header req;
    };
    struct LockState {
        int holder = -1;  // nodo que tiene el lock, -1 = libre
        std::deque<Waiter> queue;  // FIFO: se atiende en orden de llegada (sin inanición)
    };
    struct BarrierState {
        uint16_t n = 0;  // participantes que debe tener la barrera
        std::vector<Waiter> arrived;
    };

    int call_coordinator(kadp_type type, uint32_t id, uint16_t extra, uint32_t timeout_ms);
    void grant_next(uint32_t lock_id, LockState& st);

    ControlPlane& cp_;
    Membership& ms_;
    const Config& cfg_;

    // Lado cliente: los hilos de un mismo nodo toman un lock de a uno, porque el coordinador
    // conoce nodos, no hilos. Mutex + variable de condición hacen esa espera local.
    std::mutex local_lock_;
    std::condition_variable local_cv_;
    std::map<uint32_t, bool> local_held_;

    std::mutex lock_;  // protege las tablas del coordinador
    std::map<uint32_t, LockState> locks_;
    std::map<uint32_t, BarrierState> barriers_;
};
