// Directorio MSI del lado home (secciones 3.4 a 3.6). Cada nodo es home de un rango contiguo
// de páginas y guarda una DirEntry por cada una. Una página pasa por una sola transición a la
// vez (`busy`); las peticiones que llegan mientras tanto esperan en una cola FIFO por página,
// lo que serializa las escrituras y evita inanición.
//
// El home habla con un nodo por la misma conexión que ese nodo usó para su PAGE_REQUEST, nunca
// por una que abra él. Un flujo TCP es FIFO, así que un PAGE_DATA y un INVALIDATE posterior de
// la misma página no pueden adelantarse entre sí.
//
// Desviaciones del diseño (ver PLAN.md): la cola por página es un std::deque en vez del pool de
// QueuedReq del anexo A. Agregado en E3: solo se sirve una página reservada (DSM_ENOTALLOC),
// liberar una página es una transición más en la misma cola, una transición que espera
// demasiado a un nodo se abandona con DSM_ETIMEOUT, y un nodo muerto se quita de todos los
// copyset (sus páginas en M quedan LOST).
// every copyset (its M pages become LOST).
#pragma once
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "kadp_structs.h"
#include "kadp_types.h"
#include "memory.h"
#include "network.h"

class Directory {
public:
    Directory(Memory& mem, Network& data_net) : mem_(mem), data_net_(data_net) {}
    Directory(const Directory&) = delete;
    Directory& operator=(const Directory&) = delete;

    // Reserva las entradas del rango propio. Una vez, cuando se conoce el ID del nodo.
    void init(node_id_t my_id);

    // PAGE_REQUEST, FETCH_REPLY e INVALIDATE_ACK. El resto de la clase 1 es del Pager;
    // dsm.cpp registra un solo manejador de clase 1 que reparte entre los dos.
    void on_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);

    // Para la consola (E3) y las pruebas: copia de una entrada del rango propio.
    bool entry_copy(page_id_t page, DirEntry& out);

    // El allocator le dice al directorio qué páginas del rango están en uso. Pedir una página no
    // reservada se contesta con DSM_ENOTALLOC.
    void set_allocated(page_id_t first, uint32_t n_pages, bool allocated);
    // Libera una página: invalida todas las copias, pone en cero los bytes del home y reinicia la
    // entrada. Se encola detrás de la transición en curso. `done` corre cuando la página quedó
    // limpia, con su lock tomado: solo debe tocar atómicos y enviar mensajes.
    void free_page(page_id_t page, std::function<void()> done);

    // Un nodo salió o murió: olvidar sus copias, terminar las transiciones que lo esperaban y marcar
    // LOST las páginas que solo tenía él.
    void on_node_down(node_id_t node);
    // Abandona transiciones que llevan más de `timeout_ms` esperando a un nodo.
    void sweep(uint32_t timeout_ms);
    // Para la consola: la entrada más las banderas guardadas junto a ella.
    bool entry_info(page_id_t page, DirEntry& out, bool& allocated, bool& lost);

private:
    enum Phase : uint8_t { P_IDLE = 0, P_WAIT_INV = 1, P_WAIT_FETCH = 2 };  // en reposo, esperando acks de invalidación, o esperando la página del dueño
    struct Req {
        node_id_t requester;
        access_t access;
        uint32_t seq;
        std::shared_ptr<Connection> conn;
        std::function<void()> on_free;  // solo para la petición interna "liberar esta página"
    };
    struct Slot {
        DirEntry e{};
        Phase phase = P_IDLE;
        Req cur{};
        uint16_t acks_left = 0;
        uint64_t started_ms = 0;
        bool allocated = false;
        bool lost = false;
        std::deque<Req> queue;
    };

    // Lock striping otra vez: varios mutex repartidos para que páginas distintas avancen en paralelo.
    static constexpr uint32_t kStripes = 256;
    std::mutex& dir_lock(page_id_t p) { return locks_[p % kStripes]; }
    Slot* slot_of(page_id_t p);

    void on_page_request(const std::shared_ptr<Connection>& conn, const Header& h);
    void on_invalidate_ack(const Header& h);
    void on_fetch_reply(const Header& h, const uint8_t* payload);

    // Las funciones siguientes corren con dir_lock(page) tomado.
    void begin(page_id_t page, Slot& s);
    void finish(page_id_t page, Slot& s);
    void grant_write(page_id_t page, Slot& s, const uint8_t* data);
    void complete_free(page_id_t page, Slot& s);
    void fail_current(page_id_t page, Slot& s, int status);
    void send_data(page_id_t page, const Req& r, version_t version, bool grant_m, const uint8_t* data);
    void send_control(const std::shared_ptr<Connection>& conn, kadp_type type, page_id_t page, version_t version);
    void send_error(const std::shared_ptr<Connection>& conn, const Header& req, int status);
    std::shared_ptr<Connection> conn_of(node_id_t n);
    bool is_down(node_id_t n);

    Memory& mem_;
    Network& data_net_;
    node_id_t my_id_ = NODE_NONE;
    std::vector<Slot> slots_;
    std::mutex locks_[kStripes];

    std::mutex conns_lock_;  // lock hoja: nunca se toma otro lock mientras se tiene este
    std::vector<std::shared_ptr<Connection>> node_conn_;
    std::vector<bool> down_;  // protegido por conns_lock_
};
