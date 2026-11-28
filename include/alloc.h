// Reservador distribuido de páginas (sección 5.5, API 9.4). Es el "malloc" del espacio
// compartido. Cada nodo es home de un rango y guarda su mapa de páginas libres y sus registros
// de reserva. El que pide consulta a los homes por el plano de control:
//   1. un bloque contiguo que quepa en un solo rango (primero el propio, luego los demás);
//   2. si no, un bloque que cruce rangos: la cola libre de uno más el inicio de los siguientes.
//      Si una parte falla se deshace todo: la reserva es de todo o nada (atómica).
// Como las páginas son contiguas en el espacio compartido, el puntero devuelto vale en todos los
// nodos y cualquiera puede liberarlo.
//
// ALLOC_REQUEST se desvía de la tabla 6.3: también lleva la primera página, el tamaño y el
// nombre de la reserva completa, y tiene modos ANY/TAIL (flags) para que el solicitante no
// necesite conocer los mapas de otros homes. FREE_ACK devuelve el registro liberado.
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "control.h"
#include "directory.h"
#include "kadp_structs.h"
#include "memory.h"
#include "membership.h"

class Allocator {
public:
    // Una porción reservada dentro del rango de este nodo. `rec` describe la porción (first_page y
    // n_pages son los suyos); `alloc_start` es la primera página de la reserva completa.
    struct Piece {
        AllocRecord rec;
        uint32_t alloc_start;
    };

    Allocator(Memory& mem, Directory& dir, ControlPlane& cp, Membership& ms, const Config& cfg)
        : mem_(mem), dir_(dir), cp_(cp), ms_(ms), cfg_(cfg) {}

    void init(node_id_t my_id);

    // Lado solicitante. Devuelve la primera página o un código DSM_E* negativo.
    // alloc_id_out (opcional) recibe el id con que se anotaron las porciones.
    int64_t allocate(size_t size, const std::string& name, uint32_t* alloc_id_out = nullptr);
    // Libera la reserva que empieza en first_page. alloc_id_out recibe su id (los nombres los borra
    // el que llama, que conoce la tabla de nombres).
    int release(page_id_t first_page, uint32_t& alloc_id_out);

    // Lado home: ALLOC_REQUEST y FREE, en el listener de control. Nunca espera a la red.
    void on_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);

    uint32_t free_pages();
    std::vector<Piece> pieces();  // copia, para la consola
    bool piece_of(page_id_t page, Piece& out);

private:
    struct Request {
        uint32_t alloc_id = 0, first_page = 0, n_pages = 0, alloc_start = 0;
        int32_t pid = 0;
        uint64_t size = 0;
        char name[24] = {};
    };
    struct FreeJob;  // un FREE esperando que el directorio limpie sus páginas

    void on_alloc_request(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    void on_free(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);
    int reserve(const Request& r, uint16_t flags, node_id_t requester, uint32_t& first, uint32_t& count);
    bool alive(node_id_t n);
    int ask_home(node_id_t home, const Request& r, uint16_t flags, uint32_t& first, uint32_t& count);
    void give_back(const std::vector<std::pair<uint32_t, uint32_t>>& pieces, uint32_t alloc_id);
    int free_piece(node_id_t home, uint32_t alloc_id, uint32_t first, uint32_t n, ControlPlane::Reply& out);

    Memory& mem_;
    Directory& dir_;
    ControlPlane& cp_;
    Membership& ms_;
    const Config& cfg_;
    node_id_t my_id_ = NODE_NONE;
    std::atomic<uint32_t> next_id_{1};  // atómico: ids únicos aunque varios hilos reserven a la vez

    std::mutex lock_;  // alloc_lock en el orden de locks del diseño
    std::vector<uint8_t> used_;  // mapa de ocupación: una entrada por página del rango propio
    std::vector<Piece> pieces_;
};
