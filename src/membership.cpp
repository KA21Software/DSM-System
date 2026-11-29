#include "membership.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <chrono>
#include <random>

#include "log.h"

namespace {

uint64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// NodeInfo.ipv4 se guarda en orden de bytes del host en memoria; esto la convierte a texto para
// connect_to() y los logs. El formato de red (write_node_info) la serializa campo por campo en
// big-endian, como cualquier entero del protocolo (sección 6.2).
std::string ipv4_to_string(uint32_t host_order_ip) {
    in_addr a{};
    a.s_addr = htonl(host_order_ip);
    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &a, buf, sizeof buf);
    return buf;
}

// Elige la IPv4 que esta máquina anuncia: la interfaz real del laboratorio, nunca loopback ni un
// puente virtual como docker0, inalcanzable para otras máquinas. Si no hay ninguna, usa
// loopback para pruebas en la misma máquina.
uint32_t detect_local_ipv4() {
    uint32_t chosen = INADDR_LOOPBACK;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* it = list; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (it->ifa_flags & IFF_LOOPBACK) continue;
            std::string name = it->ifa_name;
            if (name.rfind("docker", 0) == 0 || name.rfind("br-", 0) == 0 || name.rfind("veth", 0) == 0) continue;
            chosen = ntohl(reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
            break;
        }
        freeifaddrs(list);
    }
    return chosen;
}

// True si `host` es una interfaz de esta máquina: el sondeo del JOIN (sección 7.1) debe saltar
// su propio slot ahí, o se enviaría un JOIN a sí mismo.
bool is_local_host(const std::string& host) {
    if (host == "127.0.0.1" || host == "localhost") return true;
    in_addr target{};
    if (inet_pton(AF_INET, host.c_str(), &target) != 1) return false;  // es un nombre: aquí no se resuelve

    bool found = false;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* it = list; it && !found; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
            if (reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr == target.s_addr) found = true;
        }
        freeifaddrs(list);
    }
    return found;
}

// Formato de red de un NodeInfo (tabla 7.1), sin los 7 bytes de relleno del struct: se lee
// campo por campo, así que no hay nada que alinear.
void write_node_info(ByteWriter& w, const NodeInfo& n) {
    w.u16(n.node_id);
    w.u8(n.state);
    w.u8(n.slot);
    w.u32(n.ipv4);
    w.u16(n.port_data);
    w.u16(n.port_ctrl);
    w.u16(n.port_hb);
    w.u16(n.port_web);
    w.u32(n.mem_pages);
    w.u32(n.free_pages);
    w.u64(n.joined_ms);
    w.u64(n.last_hb_ms);
    w.u8(n.missed_hb);
}

bool read_node_info(ByteReader& r, NodeInfo& n) {
    n.node_id = r.u16();
    n.state = r.u8();
    n.slot = r.u8();
    n.ipv4 = r.u32();
    n.port_data = r.u16();
    n.port_ctrl = r.u16();
    n.port_hb = r.u16();
    n.port_web = r.u16();
    n.mem_pages = r.u32();
    n.free_pages = r.u32();
    n.joined_ms = r.u64();
    n.last_hb_ms = r.u64();
    n.missed_hb = r.u8();
    return r.ok();
}

}  // namespace

NodePorts node_ports(const Config& cfg, uint8_t slot) {
    uint16_t base = static_cast<uint16_t>(cfg.port_base + cfg.port_stride * slot);
    return {static_cast<uint16_t>(base + 0), static_cast<uint16_t>(base + 1), static_cast<uint16_t>(base + 2),
            static_cast<uint16_t>(base + 3)};
}

// Cada proceso del mismo host usa un slot distinto, o sea otro grupo de puertos. bind falla si
// el puerto ya está ocupado, y así se detecta un slot en uso.
bool Membership::bind_slot() {
    for (uint32_t s = 0; s < cfg_.max_nodes_per_host; s++) {
        NodePorts ports = node_ports(cfg_, static_cast<uint8_t>(s));
        if (ctrl_net_.listen(ports.ctrl) != DSM_OK) continue;
        if (hb_net_.listen(ports.hb) != DSM_OK) {
            ctrl_net_.stop();  // libera el puerto de control para que el siguiente slot empiece limpio
            continue;
        }
        slot_ = static_cast<uint8_t>(s);
        LOG_INFO("bound slot %u (control port %u, heartbeat port %u)", slot_, ports.ctrl, ports.hb);
        return true;
    }
    LOG_ERROR("no free slot in 0..%u on this host", cfg_.max_nodes_per_host - 1);
    return false;
}

bool Membership::found_cluster() {
    NodePorts ports = node_ports(cfg_, slot_);
    NodeInfo info{};
    info.node_id = 0;
    info.state = ALIVE;
    info.slot = slot_;
    info.ipv4 = local_ipv4_;
    info.port_data = ports.data;
    info.port_ctrl = ports.ctrl;
    info.port_hb = ports.hb;
    info.port_web = ports.web;
    info.mem_pages = cfg_.pages_per_node();
    info.free_pages = info.mem_pages;
    info.joined_ms = info.last_hb_ms = now_ms();

    // unique_lock sobre shared_mutex = acceso exclusivo (escritor).
    std::unique_lock<std::shared_mutex> lk(nodes_lock_);
    nodes_.clear();
    nodes_.push_back(info);
    my_id_ = 0;
    lk.unlock();
    LOG_INFO("no existing cluster found: founding it as node 0");
    return true;
}

// Devuelve DSM_OK si entró, DSM_ENODEDOWN si nadie contestó tras dos pasadas (el que llama debe
// fundar el clúster), o un rechazo definitivo (DSM_ECONFIG, DSM_EFULL) de un coordinador que sí
// existe: en ese caso no se debe fundar un segundo clúster inconsistente.
int Membership::join_existing() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> jitter_ms(0, 500);

    for (int attempt = 0; attempt < 2; attempt++) {
        // Espera aleatoria (jitter): evita que dos nodos que arrancan a la vez reintenten
        // sincronizados y funden dos clústeres.
        if (attempt == 1) std::this_thread::sleep_for(std::chrono::milliseconds(jitter_ms(gen)));

        for (const auto& host : cfg_.hosts) {
            for (uint32_t s = 0; s < cfg_.max_nodes_per_host; s++) {
                if (is_local_host(host) && s == slot_) continue;  // ese candidato sería yo mismo

                NodePorts ports = node_ports(cfg_, static_cast<uint8_t>(s));
                auto conn = ctrl_net_.connect_to(host, ports.ctrl, cfg_.connect_timeout_ms);
                if (!conn) continue;  // nadie ahí (todavía)

                uint32_t seq = seq_.fetch_add(1);
                {
                    std::lock_guard<std::mutex> lk(join_wait_lock_);
                    join_wait_pending_ = true;
                    join_wait_seq_ = seq;
                }

                std::vector<uint8_t> payload;
                ByteWriter w(payload);
                w.u32(local_ipv4_);
                w.u8(slot_);
                w.u32(cfg_.pages_per_node());
                w.u32(config_hash(cfg_));

                Header h;
                h.type = JOIN;
                h.seq = seq;
                if (ctrl_net_.send(conn, h, payload.data(), payload.size()) != DSM_OK) continue;

                // Se duerme hasta que el hilo listener reciba la respuesta o venza el plazo.
                std::unique_lock<std::mutex> lk(join_wait_lock_);
                bool answered = join_wait_cv_.wait_for(lk, std::chrono::milliseconds(cfg_.request_timeout_ms),
                                                        [&] { return !join_wait_pending_; });
                if (!answered) {
                    join_wait_pending_ = false;  // que una respuesta tardía no se asocie a este intento
                    lk.unlock();
                    LOG_INFO("no answer from %s:%u, trying next candidate", host.c_str(), ports.ctrl);
                    conn->close_now();
                    continue;
                }
                int status = join_wait_status_;
                lk.unlock();

                if (status == DSM_ECONFIG || status == DSM_EFULL) {
                    LOG_ERROR("join rejected by %s:%u: status %d", host.c_str(), ports.ctrl, status);
                    return status;
                }
                if (status != DSM_OK) {
                    LOG_INFO("%s:%u is not the coordinator, trying next candidate", host.c_str(), ports.ctrl);
                    conn->close_now();
                    continue;
                }

                std::unique_lock<std::shared_mutex> nlk(nodes_lock_);
                nodes_ = join_wait_table_;
                my_id_ = join_wait_id_;
                size_t known = nodes_.size();
                nlk.unlock();
                if (names_import_) names_import_(join_wait_names_.data(), join_wait_names_.size(), join_wait_n_names_);
                LOG_INFO("joined the cluster as node %u (%zu known nodes)", my_id_, known);
                return DSM_OK;
            }
        }
    }
    return DSM_ENODEDOWN;
}

// Secuencia: elegir IP, ocupar un slot, registrar manejadores, arrancar los listeners, entrar o
// fundar el clúster y lanzar el hilo de heartbeat.
int Membership::join() {
    local_ipv4_ = detect_local_ipv4();
    if (!bind_slot()) return DSM_ENET;

    ctrl_net_.set_handler(msg_class(JOIN), [this](const std::shared_ptr<Connection>& c, const Header& h,
                                                   const uint8_t* p) { on_ctrl_message(c, h, p); });
    ctrl_net_.set_handler(msg_class(KADP_ERROR), [this](const std::shared_ptr<Connection>& c, const Header& h,
                                                         const uint8_t* p) { on_ctrl_error(c, h, p); });
    hb_net_.set_handler(msg_class(HEARTBEAT), [this](const std::shared_ptr<Connection>& c, const Header& h,
                                                      const uint8_t* p) { on_heartbeat(c, h, p); });
    ctrl_net_.start();
    hb_net_.start();

    int rc = join_existing();
    if (rc == DSM_ENODEDOWN) {
        if (!found_cluster()) return DSM_ENET;
    } else if (rc != DSM_OK) {
        return rc;
    }

    running_ = true;
    hb_thread_ = std::thread(&Membership::heartbeat_loop, this);
    return DSM_OK;
}

void Membership::stop() {
    running_ = false;
    if (hb_thread_.joinable()) hb_thread_.join();
    ctrl_net_.stop();
    hb_net_.stop();
}

node_id_t Membership::coordinator_id() const {
    // shared_lock = acceso compartido (lector).
    std::shared_lock<std::shared_mutex> lk(nodes_lock_);
    for (const NodeInfo& n : nodes_)
        if (n.state != DEAD && n.state != LEFT) return n.node_id;
    return NODE_NONE;
}

bool Membership::is_coordinator() const { return my_id_ != NODE_NONE && coordinator_id() == my_id_; }

void Membership::leave() {
    if (my_id_ == NODE_NONE || !send_fn_) return;
    Header h;
    h.type = LEAVE;
    send_to_others(h, nullptr, 0, NODE_NONE);
    LOG_INFO("LEAVE sent");
}

void Membership::send_to_others(Header h, const void* payload, size_t len, node_id_t skip) {
    if (!send_fn_) return;
    for (const NodeInfo& n : snapshot()) {
        if (n.node_id == my_id_ || n.node_id == skip || n.state == DEAD || n.state == LEFT) continue;
        Header copy = h;
        copy.seq = 0;
        send_fn_(n.node_id, copy, payload, len);
    }
}

// Marca `id` como DEAD aquí y avisa a los demás. Se espera que solo lo llame el coordinador (el
// resto se entera por NODE_DEAD), pero un anuncio repetido no hace daño: mark_down() actúa una
// sola vez por nodo.
void Membership::announce_dead(node_id_t id) {
    mark_down(id, DEAD);
    std::vector<uint8_t> payload;
    ByteWriter w(payload);
    w.u16(id);
    Header h;
    h.type = NODE_DEAD;
    send_to_others(h, payload.data(), payload.size(), id);
}

void Membership::mark_down(node_id_t id, node_state_t how) {
    {
        std::unique_lock<std::shared_mutex> lk(nodes_lock_);
        if (id >= nodes_.size() || id == my_id_) return;
        NodeInfo& n = nodes_[id];
        if (n.state == DEAD || n.state == LEFT) return;
        n.state = how;
    }
    if (how == LEFT) LOG_INFO("node %u LEFT the cluster", id);
    else LOG_ERROR("node %u is DEAD", id);
    // El manejador se llama sin el lock, para no invertir el orden de locks con otros módulos.
    if (down_handler_) down_handler_(id, how == LEFT);
}

bool Membership::node_info(node_id_t id, NodeInfo& out) const {
    std::shared_lock<std::shared_mutex> lk(nodes_lock_);
    if (id >= nodes_.size()) return false;
    out = nodes_[id];
    return true;
}

std::vector<NodeInfo> Membership::snapshot() const {
    std::shared_lock<std::shared_mutex> lk(nodes_lock_);
    return nodes_;
}

node_id_t Membership::add_node_locked(const NodeInfo& info) {
    if (info.node_id == nodes_.size()) {
        nodes_.push_back(info);
    } else if (info.node_id < nodes_.size()) {
        nodes_[info.node_id] = info;  // JOIN_ACK/NODE_ANNOUNCE repetido: se actualiza en su lugar
    } else {
        LOG_WARN("node %u announced out of order (only know %zu nodes), ignored", info.node_id, nodes_.size());
    }
    return info.node_id;
}

void Membership::on_ctrl_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload) {
    switch (h.type) {
        case JOIN:
            handle_join(conn, h, payload);
            break;
        case JOIN_ACK:
            handle_join_ack(h, payload);
            break;
        case NODE_ANNOUNCE:
            handle_node_announce(h, payload);
            break;
        case NODE_DEAD:
            handle_node_dead(h, payload);
            break;
        case LEAVE:
            handle_leave(h);
            break;
        default:
            LOG_DEBUG("ignored control message type 0x%02x", h.type);
            break;
    }
}

void Membership::on_ctrl_error(const std::shared_ptr<Connection>&, const Header& h, const uint8_t* payload) {
    if (reply_hook_ && reply_hook_(h, payload)) return;
    std::lock_guard<std::mutex> lk(join_wait_lock_);
    if (join_wait_pending_ && h.seq == join_wait_seq_) {
        join_wait_status_ = h.status;
        join_wait_pending_ = false;
        join_wait_cv_.notify_all();
    }
}

// Lado coordinador de un JOIN: validar, asignar ID, responder con la tabla y anunciar al nuevo.
void Membership::handle_join(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload) {
    ByteReader r(payload, h.payload_len);
    uint32_t ipv4 = r.u32();
    uint8_t slot = r.u8();
    uint32_t mem_pages = r.u32();
    uint32_t hash = r.u32();
    if (!r.ok()) {
        LOG_WARN("malformed JOIN, ignored");
        return;
    }

    auto reject = [&](int status) {
        Header e;
        e.type = KADP_ERROR;
        e.seq = h.seq;
        e.src_node = my_id_;
        e.status = static_cast<int16_t>(status);
        ctrl_net_.send(conn, e, nullptr, 0);
    };
    auto send_ack = [&](node_id_t id, const std::vector<NodeInfo>& table) {
        std::vector<uint8_t> ack_payload;
        ByteWriter w(ack_payload);
        w.u16(id);
        w.u16(static_cast<uint16_t>(table.size()));
        std::vector<uint8_t> names;
        uint16_t n_names = names_export_ ? names_export_(names) : 0;
        w.u16(n_names);
        for (const auto& n : table) write_node_info(w, n);
        w.bytes(names.data(), names.size());
        Header ack;
        ack.type = JOIN_ACK;
        ack.seq = h.seq;
        ack.src_node = my_id_;
        ctrl_net_.send(conn, ack, ack_payload.data(), ack_payload.size());
    };

    // Simplificación de E2: no hay reenvío FORWARDED de varios saltos (sección 7.1, paso 5). El
    // sondeo del que entra (join_existing()) prueba cada candidato hasta llegar al coordinador, así
    // que rechazar basta para que siga.
    if (!is_coordinator()) {
        LOG_INFO("not the coordinator, rejecting JOIN from slot %u", slot);
        reject(DSM_ENODEDOWN);
        return;
    }
    if (hash != config_hash(cfg_)) {
        LOG_WARN("JOIN from slot %u rejected: config_hash mismatch", slot);
        reject(DSM_ECONFIG);
        return;
    }

    std::unique_lock<std::shared_mutex> lk(nodes_lock_);

    // Un reintento puede cruzarse con una respuesta lenta pero no perdida: el mismo (ipv4, slot) es
    // el mismo nodo físico preguntando otra vez, así que recupera su id en vez de recibir otro.
    node_id_t stale_id = NODE_NONE;
    for (const auto& n : nodes_) {
        if (n.ipv4 != ipv4 || n.slot != slot || n.state == LEFT || n.state == DEAD) continue;
        if (now_ms() - n.joined_ms > 2ULL * cfg_.request_timeout_ms) {
            // Demasiado tarde para ser un reintento: otro proceso reemplazó al anterior en el mismo slot,
            // así que la encarnación vieja (y sus páginas) ya no existe. Abajo recibe un id nuevo.
            stale_id = n.node_id;
            continue;
        }
        node_id_t existing_id = n.node_id;
        if (static_cast<size_t>(existing_id) >= ctrl_conn_.size()) ctrl_conn_.resize(existing_id + 1);
        ctrl_conn_[existing_id] = conn;  // la conexión nueva del reintento reemplaza a la vieja
        std::vector<NodeInfo> table_copy = nodes_;
        lk.unlock();
        LOG_INFO("node %u re-joined (a retry of an earlier reply), resending its assignment", existing_id);
        send_ack(existing_id, table_copy);
        return;
    }

    if (nodes_.size() >= cfg_.max_nodes) {
        lk.unlock();
        LOG_WARN("JOIN from slot %u rejected: cluster full (%u ids used)", slot, cfg_.max_nodes);
        reject(DSM_EFULL);
        return;
    }
    if (stale_id != NODE_NONE) {
        lk.unlock();
        // Se suelta el lock antes de llamar a otros módulos y se vuelve a tomar después.
        announce_dead(stale_id);
        lk.lock();
    }

    NodePorts ports = node_ports(cfg_, slot);
    NodeInfo info{};
    info.node_id = static_cast<node_id_t>(nodes_.size());
    info.state = ALIVE;
    info.slot = slot;
    info.ipv4 = ipv4;
    info.port_data = ports.data;
    info.port_ctrl = ports.ctrl;
    info.port_hb = ports.hb;
    info.port_web = ports.web;
    info.mem_pages = mem_pages;
    info.free_pages = mem_pages;
    info.joined_ms = info.last_hb_ms = now_ms();

    node_id_t new_id = add_node_locked(info);
    if (static_cast<size_t>(new_id) >= ctrl_conn_.size()) ctrl_conn_.resize(new_id + 1);
    ctrl_conn_[new_id] = conn;  // se mantiene abierta para llegar luego a este nodo
    std::vector<NodeInfo> table_copy = nodes_;
    lk.unlock();

    LOG_INFO("node %u joined (ip %s, slot %u)", new_id, ipv4_to_string(ipv4).c_str(), slot);
    send_ack(new_id, table_copy);

    // table_copy, recién enviada, ya incluye al nodo nuevo, así que él no necesita este anuncio.
    std::vector<uint8_t> announce_payload;
    ByteWriter aw(announce_payload);
    write_node_info(aw, info);
    Header announce;
    announce.type = NODE_ANNOUNCE;
    announce.seq = seq_.fetch_add(1);
    announce.src_node = my_id_;

    // Por el plano de control y no por ctrl_conn_: tras un cambio de coordinador este nodo no tiene
    // enlaces aceptados de los miembros viejos, pero siempre puede conectarse a ellos.
    send_to_others(announce, announce_payload.data(), announce_payload.size(), new_id);
}


void Membership::handle_join_ack(const Header& h, const uint8_t* payload) {
    std::lock_guard<std::mutex> lk(join_wait_lock_);
    if (!join_wait_pending_ || h.seq != join_wait_seq_) return;  // no es nuestra o ya nos rendimos

    ByteReader r(payload, h.payload_len);
    uint16_t assigned_id = r.u16();
    uint16_t n_nodes = r.u16();
    uint16_t n_names = r.u16();

    std::vector<NodeInfo> table;
    table.reserve(n_nodes);
    for (uint16_t i = 0; i < n_nodes && r.ok(); i++) {
        NodeInfo info{};
        if (!read_node_info(r, info)) break;
        table.push_back(info);
    }

    if (!r.ok() || table.size() != n_nodes) {
        join_wait_status_ = DSM_EPROTO;
    } else {
        join_wait_status_ = DSM_OK;
        join_wait_id_ = assigned_id;
        join_wait_table_ = std::move(table);
        join_wait_n_names_ = n_names;
        join_wait_names_.resize(r.remaining());
        r.bytes(join_wait_names_.data(), join_wait_names_.size());
    }
    join_wait_pending_ = false;
    join_wait_cv_.notify_all();
}

void Membership::handle_node_dead(const Header& h, const uint8_t* payload) {
    ByteReader r(payload, h.payload_len);
    node_id_t dead = r.u16();
    if (!r.ok()) return;
    if (dead == my_id_) {
        LOG_ERROR("the cluster declared this node DEAD (heartbeats did not reach it)");
        return;
    }
    mark_down(dead, DEAD);
}

void Membership::handle_leave(const Header& h) {
    if (h.src_node != NODE_NONE) mark_down(h.src_node, LEFT);
}

void Membership::handle_node_announce(const Header& h, const uint8_t* payload) {
    ByteReader r(payload, h.payload_len);
    NodeInfo info{};
    if (!read_node_info(r, info) || !r.ok()) {
        LOG_WARN("malformed NODE_ANNOUNCE, ignored");
        return;
    }

    std::unique_lock<std::shared_mutex> lk(nodes_lock_);
    bool is_new = info.node_id == nodes_.size();
    add_node_locked(info);
    lk.unlock();

    if (is_new) LOG_INFO("node %u announced (ip %s, slot %u)", info.node_id, ipv4_to_string(info.ipv4).c_str(), info.slot);
}

void Membership::on_heartbeat(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload) {
    if (h.type != HEARTBEAT || h.src_node == NODE_NONE) return;
    ByteReader r(payload, h.payload_len);
    uint32_t free_pages = r.u32();
    r.u32();  // fallos: aún sin pager que informar (E2)
    r.u64();  // reloj del emisor: no se usa, ver last_hb_ms
    if (!r.ok()) return;

    std::unique_lock<std::shared_mutex> lk(nodes_lock_);
    if (h.src_node >= nodes_.size()) return;  // de un nodo del que aún no nos han avisado
    NodeInfo& n = nodes_[h.src_node];
    if (n.state == DEAD || n.state == LEFT) return;  // oficialmente fuera; debe volver a entrar como nodo nuevo
    bool was_down = n.missed_hb > 0 || n.state != ALIVE;
    // Se usa nuestro reloj y no el del emisor: no se asume que los relojes estén sincronizados, y
    // last_hb_ms solo mide tiempo transcurrido en este nodo.
    n.last_hb_ms = now_ms();
    n.free_pages = free_pages;
    n.missed_hb = 0;
    n.state = ALIVE;

    if (h.src_node >= hb_conn_.size()) hb_conn_.resize(h.src_node + 1);
    if (!hb_conn_[h.src_node] || hb_conn_[h.src_node]->closed.load()) hb_conn_[h.src_node] = conn;
    lk.unlock();

    if (was_down) LOG_INFO("node %u is ALIVE again", h.src_node);
}

// Envía un latido a cada nodo vivo: "sigo aquí" más las páginas libres.
void Membership::send_heartbeats() {
    std::vector<NodeInfo> table = snapshot();
    uint32_t free_pages = free_pages_fn_ ? free_pages_fn_() : cfg_.pages_per_node();

    std::vector<uint8_t> payload;
    ByteWriter w(payload);
    w.u32(free_pages);
    w.u32(0);  // fallos: aún sin pager que informar (E2)
    w.u64(static_cast<uint64_t>(now_ms()));

    for (const auto& peer : table) {
        if (peer.node_id == my_id_ || peer.state == DEAD || peer.state == LEFT) continue;

        std::shared_ptr<Connection> conn;
        {
            std::shared_lock<std::shared_mutex> lk(nodes_lock_);
            if (peer.node_id < hb_conn_.size()) conn = hb_conn_[peer.node_id];
        }
        if (!conn || conn->closed.load()) {
            conn = hb_net_.connect_to(ipv4_to_string(peer.ipv4), peer.port_hb, cfg_.connect_timeout_ms);
            if (!conn) continue;  // puede estar caído; check_missed_heartbeats() lo notará
            std::unique_lock<std::shared_mutex> lk(nodes_lock_);
            if (peer.node_id >= hb_conn_.size()) hb_conn_.resize(peer.node_id + 1);
            hb_conn_[peer.node_id] = conn;
        }

        Header h;
        h.type = HEARTBEAT;
        h.src_node = my_id_;
        h.seq = seq_.fetch_add(1);
        hb_net_.send(conn, h, payload.data(), payload.size());
    }
}

// Detector de fallos: cuenta latidos perdidos. ALIVE -> SUSPECT -> DEAD. El estado intermedio
// evita declarar muerto a un nodo por un retraso momentáneo.
void Membership::check_missed_heartbeats() {
    uint64_t now = now_ms();
    std::vector<node_id_t> gone;
    {
        std::unique_lock<std::shared_mutex> lk(nodes_lock_);
        for (auto& n : nodes_) {
            if (n.node_id == my_id_ || n.state == DEAD || n.state == LEFT) continue;
            if (now - n.last_hb_ms < cfg_.hb_interval_ms) continue;  // se supo de él hace poco

            n.missed_hb++;
            if (n.missed_hb == cfg_.hb_suspect_after && n.state == ALIVE) {
                n.state = SUSPECT;
                LOG_WARN("node %u is now SUSPECT (%u missed heartbeats)", n.node_id, n.missed_hb);
            } else if (n.missed_hb >= cfg_.hb_dead_after && n.state == SUSPECT) {
                gone.push_back(n.node_id);
            }
        }
    }
    // Se hace oficial fuera del lock porque el down handler toca otros módulos. Cada nodo lo hace
    // con sus propios latidos; el NODE_DEAD del coordinador solo pone de acuerdo a los que aún no
    // lo notaron (sección 7.3).
    for (node_id_t id : gone) {
        mark_down(id, DEAD);
        if (is_coordinator()) {
            std::vector<uint8_t> payload;
            ByteWriter w(payload);
            w.u16(id);
            Header h;
            h.type = NODE_DEAD;
            send_to_others(h, payload.data(), payload.size(), id);
        }
    }
}

// Hilo de heartbeat: un tic cada hb_interval_ms.
void Membership::heartbeat_loop() {
    uint64_t next_tick = now_ms();
    while (running_.load()) {
        if (now_ms() >= next_tick) {
            check_missed_heartbeats();
            send_heartbeats();
            next_tick = now_ms() + cfg_.hb_interval_ms;
        }
        // Siestas cortas en vez de una larga, para que stop() haga efecto pronto.
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(50, cfg_.hb_interval_ms)));
    }
}
