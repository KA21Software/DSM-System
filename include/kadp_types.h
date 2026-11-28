// Tipos comunes a todos los módulos (anexo C del documento de diseño).
#pragma once
#include <cstddef>
#include <cstdint>

#include "dsm.h"

using node_id_t = uint16_t;
using page_id_t = uint32_t;
using alloc_id_t = uint32_t;
using seq_t = uint32_t;
using version_t = uint32_t;

// Estados de coherencia MSI de una página: I = inválida, S = compartida (solo lectura),
// M = modificada (un único nodo puede escribir). Los *_P son transitorios: ya se pidió la
// página y se espera respuesta (P = pendiente). El directorio usa su propio estado.
enum page_state_t : uint8_t { I = 0, S = 1, M = 2, IS_P = 3, IM_P = 4, SM_P = 5 };
enum dir_state_t : uint8_t { D_SHARED = 0, D_MODIFIED = 1 };
enum access_t : uint8_t { ACC_READ = 0, ACC_WRITE = 1 };
enum node_state_t : uint8_t { ALIVE = 0, SUSPECT = 1, DEAD = 2, LEFT = 3 };

constexpr uint32_t KADP_MAGIC = 0x4B414450;  // 'KADP'
constexpr uint8_t KADP_VERSION = 1;
constexpr size_t KADP_HDR_LEN = 40;

enum kadp_flags : uint16_t {
    F_IS_REPLY = 1, F_ACCESS_WRITE = 2, F_GRANT_M = 4, F_FORWARDED = 8, F_BROADCAST = 16,  // respuesta, escritura, concesión M, reenvío y difusión
    F_ALLOC_ANY = 32,  // ALLOC_REQUEST: el home elige las páginas (first fit en su rango)
    F_ALLOC_TAIL = 64  // ALLOC_REQUEST: el home entrega la cola libre de su rango (reservas entre rangos)
};

// El nibble alto es la clase del mensaje (type >> 4); el hilo listener lo usa para enrutar.
enum kadp_type : uint8_t {
    PAGE_REQUEST = 0x10, PAGE_DATA = 0x11, UPGRADE_ACK = 0x12, INVALIDATE = 0x13,
    INVALIDATE_ACK = 0x14, FETCH = 0x15, FETCH_INVALIDATE = 0x16, FETCH_REPLY = 0x17,
    ALLOC_REQUEST = 0x20, ALLOC_REPLY = 0x21, FREE = 0x22, FREE_ACK = 0x23,
    NAME_REGISTER = 0x24, NAME_LOOKUP = 0x25, NAME_REPLY = 0x26, NAME_ANNOUNCE = 0x27,
    NAME_REMOVE = 0x28,  // no está en las tablas de E1: dsm_free debe borrar el nombre en el coordinador
    JOIN = 0x30, JOIN_ACK = 0x31, NODE_ANNOUNCE = 0x32, HEARTBEAT = 0x33, LEAVE = 0x34,
    NODE_DEAD = 0x35,
    STATS_REQUEST = 0x40, STATS_REPLY = 0x41, PAGE_TABLE_REQUEST = 0x42,
    PAGE_TABLE_REPLY = 0x43, ALLOCS_REQUEST = 0x44, ALLOCS_REPLY = 0x45,
    LOCK_ACQUIRE = 0x50, LOCK_GRANT = 0x51, LOCK_RELEASE = 0x52,
    BARRIER_ENTER = 0x53, BARRIER_RELEASE = 0x54,
    KADP_ERROR = 0xF0
};

// Los códigos DSM_E* (tabla 6.6) están en dsm.h: el protocolo (header.status) y la API
// pública los comparten.
