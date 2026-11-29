#include "sync.h"

#include <unistd.h>

#include "log.h"

namespace {
std::vector<uint8_t> id_payload(uint32_t id, uint16_t extra, bool with_extra) {
    std::vector<uint8_t> p;
    ByteWriter w(p);
    w.u32(id);
    if (with_extra) w.u16(extra);
    return p;
}
}  // namespace

// ------------------------------------------------------------------ client side

// Solo LOCK_ACQUIRE se repite si el coordinador resulta caído: aún no se concedió nada y el
// nuevo coordinador empieza con tablas vacías. Una barrera que falló con DSM_ENODEDOWN falló a
// propósito (murió un participante) y volver a entrar contaría dos veces.
int Sync::call_coordinator(kadp_type type, uint32_t id, uint16_t extra, uint32_t timeout_ms) {
    const int attempts = type == LOCK_ACQUIRE ? 3 : 1;
    for (int attempt = 0; attempt < attempts; attempt++) {
        node_id_t coord = ms_.coordinator_id();
        if (coord == NODE_NONE) return DSM_ENODEDOWN;
        auto payload = id_payload(id, extra, type == BARRIER_ENTER);
        Header h;
        h.type = type;
        ControlPlane::Reply rep;
        int rc = cp_.call(coord, h, payload.data(), payload.size(), rep, timeout_ms);
        if (rc != DSM_ENODEDOWN) return rc;
        // Inalcanzable o ya no es coordinador: dar un momento a la elección.
        usleep(300 * 1000);
        if (ms_.coordinator_id() == coord && attempt > 0) break;
    }
    return DSM_ENODEDOWN;
}

// Dos niveles de exclusión: primero entre los hilos de este nodo (variable de condición) y
// luego entre nodos (coordinador). wait suelta el mutex mientras duerme, sin espera activa.
int Sync::lock(uint32_t lock_id) {
    {
        std::unique_lock<std::mutex> lk(local_lock_);
        local_cv_.wait(lk, [&] { return !local_held_[lock_id]; });
        local_held_[lock_id] = true;
    }
    int rc = call_coordinator(LOCK_ACQUIRE, lock_id, 0, 0);  // timeout 0: se bloquea hasta que el lock sea concedido
    if (rc != DSM_OK) {
        std::lock_guard<std::mutex> lk(local_lock_);
        local_held_[lock_id] = false;
        local_cv_.notify_all();
    }
    return rc;
}

int Sync::unlock(uint32_t lock_id) {
    {
        std::lock_guard<std::mutex> lk(local_lock_);
        if (!local_held_[lock_id]) return DSM_EINVAL;
    }
    int rc = call_coordinator(LOCK_RELEASE, lock_id, 0, cfg_.request_timeout_ms);
    std::lock_guard<std::mutex> lk(local_lock_);
    local_held_[lock_id] = false;
    local_cv_.notify_all();
    return rc;
}

// Barrera: nadie continúa hasta que lleguen n_participants.
int Sync::barrier(uint32_t barrier_id, uint16_t n_participants) {
    if (n_participants == 0) return DSM_EINVAL;
    return call_coordinator(BARRIER_ENTER, barrier_id, n_participants, 0);
}

// ------------------------------------------------------------ coordinator side

// Entrega el lock al siguiente de la cola FIFO que siga vivo, o lo deja libre.
void Sync::grant_next(uint32_t, LockState& st) {
    while (!st.queue.empty()) {
        Waiter w = st.queue.front();
        st.queue.pop_front();
        NodeInfo info{};
        if (!ms_.node_info(w.node, info) || info.state == DEAD || info.state == LEFT) continue;
        st.holder = w.node;
        cp_.reply(w.conn, w.req, LOCK_GRANT, DSM_OK);
        return;
    }
    st.holder = -1;
}

void Sync::on_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload) {
    ByteReader r(payload, h.payload_len);
    uint32_t id = r.u32();
    uint16_t n = h.type == BARRIER_ENTER ? r.u16() : 0;
    if (!r.ok()) return cp_.reply(conn, h, h.type == LOCK_ACQUIRE ? LOCK_GRANT : static_cast<kadp_type>(h.type), DSM_EPROTO);

    if (!ms_.is_coordinator()) {
        return cp_.reply(conn, h, h.type == BARRIER_ENTER ? BARRIER_RELEASE : LOCK_GRANT, DSM_ENODEDOWN);
    }

    // Lado coordinador. Corre en el listener: nunca se bloquea; si el lock está ocupado solo guarda
    // al solicitante y responde más tarde. La respuesta tardía es lo que "despierta" al nodo.
    std::lock_guard<std::mutex> lk(lock_);
    Waiter w{h.src_node, conn, h};
    switch (h.type) {
        case LOCK_ACQUIRE: {
            LockState& st = locks_[id];
            if (st.holder < 0) {
                st.holder = h.src_node;
                cp_.reply(conn, h, LOCK_GRANT, DSM_OK);
            } else {
                st.queue.push_back(w);  // FIFO; la contesta grant_next()
                LOG_DEBUG("lock %u held by node %d, node %u queued", id, st.holder, h.src_node);
            }
            break;
        }
        case LOCK_RELEASE: {
            auto it = locks_.find(id);
            if (it == locks_.end() || it->second.holder != h.src_node) {
                cp_.reply(conn, h, LOCK_RELEASE, DSM_EINVAL);
                break;
            }
            cp_.reply(conn, h, LOCK_RELEASE, DSM_OK);
            grant_next(id, it->second);
            break;
        }
        case BARRIER_ENTER: {
            BarrierState& b = barriers_[id];
            if (n == 0 || (!b.arrived.empty() && b.n != n)) {
                cp_.reply(conn, h, BARRIER_RELEASE, DSM_EINVAL);
                break;
            }
            b.n = n;
            b.arrived.push_back(w);
            // Llegaron todos: se responde a cada uno y la barrera se reinicia.
            if (b.arrived.size() >= b.n) {
                LOG_INFO("barrier %u released (%u participants)", id, b.n);
                for (Waiter& a : b.arrived) cp_.reply(a.conn, a.req, BARRIER_RELEASE, DSM_OK);
                barriers_.erase(id);
            }
            break;
        }
        default:
            break;
    }
}

// Si muere un nodo se liberan sus locks, para que no queden tomados para siempre.
void Sync::on_node_down(node_id_t node) {
    if (!ms_.is_coordinator()) return;
    std::lock_guard<std::mutex> lk(lock_);
    for (auto& kv : locks_) {
        LockState& st = kv.second;
        for (auto it = st.queue.begin(); it != st.queue.end();)
            it = (it->node == node) ? st.queue.erase(it) : it + 1;
        if (st.holder == static_cast<int>(node)) {
            LOG_WARN("lock %u was held by dead node %u: released", kv.first, node);
            grant_next(kv.first, st);
        }
    }
    for (auto& kv : barriers_)
        for (Waiter& a : kv.second.arrived)
            if (a.node != node) cp_.reply(a.conn, a.req, BARRIER_RELEASE, DSM_ENODEDOWN);
    barriers_.clear();
}
