// Tabla de reservas con nombre (secciones 5.5 y 9.4). El coordinador es el único escritor:
// decide quién registra primero un nombre y anuncia cada cambio; cada nodo tiene una réplica
// completa, así dsm_lookup es local y un nodo que entra después recibe la tabla en el JOIN_ACK.
// Un solo escritor evita carreras entre nodos sin necesitar un consenso. NAME_REGISTER,
// NAME_REMOVE y NAME_ANNOUNCE (byte de operación + NameEntry) se desvían un poco de la tabla
// 6.3: NAME_REMOVE es nuevo y el anuncio dice si agrega o quita.
#pragma once
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "config.h"
#include "control.h"
#include "kadp_structs.h"
#include "membership.h"

class Names {
public:
    Names(ControlPlane& cp, Membership& ms, const Config& cfg) : cp_(cp), ms_(ms), cfg_(cfg) {}

    // Pide al coordinador registrar `e`. DSM_OK; o DSM_EEXIST con `e` reemplazada por la entrada
    // que ya tiene ese nombre (para usarla si el tamaño coincide).
    int register_name(NameEntry& e);
    // Primero la réplica local y luego el coordinador (el anuncio puede venir en camino).
    int lookup(const std::string& name, NameEntry& out);
    int remove_by_alloc(uint32_t alloc_id);

    // Listener de control: NAME_REGISTER, NAME_LOOKUP, NAME_REMOVE (coordinador) y NAME_ANNOUNCE (todos).
    void on_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload);

    std::vector<NameEntry> all();
    // Apoyo para JOIN_ACK.
    uint16_t export_all(std::vector<uint8_t>& out);
    void import_all(const uint8_t* data, size_t len, uint16_t count);

    static constexpr size_t kMaxNames = 128;

private:
    void put(const NameEntry& e);
    bool find(const std::string& name, NameEntry& out);
    void announce(uint8_t op, const NameEntry& e);

    ControlPlane& cp_;
    Membership& ms_;
    const Config& cfg_;
    std::mutex lock_;  // names_lock en el orden de locks del diseño
    std::map<std::string, NameEntry> table_;
};

void write_name_entry(ByteWriter& w, const NameEntry& e);
bool read_name_entry(ByteReader& r, NameEntry& e);
