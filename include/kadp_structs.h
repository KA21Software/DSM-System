// Estructuras internas (anexo A del diseño). Los tamaños son parte del diseño:
// los static_assert del final hacen fallar la compilación si el relleno (padding) los cambia.
#pragma once
#include <semaphore.h>

#include <atomic>

#include "kadp_types.h"

struct PageEntry {  // 16 B, entrada de la tabla de páginas local
    uint8_t state;  // page_state_t
    uint8_t flags;  // ALLOCATED | HOME | LOST
    uint16_t waiters_head;  // cabeza de la lista de hilos esperando esta página (0xFFFF = ninguno)
    uint32_t version;
    uint32_t alloc_id;
    uint32_t alloc_order;
};

// Bits de PageEntry.flags (tabla 3.1) y la marca "sin esperadores" de waiters_head.
constexpr uint8_t PG_ALLOCATED = 1;
constexpr uint8_t PG_HOME = 2;  // este nodo es el home de la página
constexpr uint8_t PG_LOST = 4;  // el home murió
constexpr uint16_t NO_WAITER = 0xFFFF;

// Directorio: el home de cada página anota quién tiene copia. Es lo que permite mantener la
// coherencia sin un servidor central.
struct DirEntry {  // 24 B, la mantiene el nodo home
    uint16_t owner;
    uint8_t state;
    uint8_t busy;  // hay una transacción en curso: las demás peticiones esperan en cola (FIFO)
    uint16_t queue_head;
    uint16_t queue_tail;
    uint64_t copyset;  // bitmap de nodos con copia, por eso max_nodes <= 64
    uint32_t version;
    uint16_t replica_node;
    uint16_t txn_idx;
};

// Transacción en curso en el home (por ejemplo, esperando confirmaciones de invalidación).
struct HomeTxn {  // 24 B
    uint32_t page_id;
    uint16_t requester;
    uint8_t access;
    uint8_t phase;
    uint32_t req_seq;
    uint16_t acks_left;
    uint16_t pad;
    uint64_t started_ms;
};

struct QueuedReq {  // 12 B, petición en espera de que la página se desocupe
    uint16_t requester;
    uint8_t access;
    uint8_t pad0;
    uint32_t req_seq;
    uint16_t next;
    uint16_t pad1;
};

// Ranura de un fallo de página. La toca el manejador de SIGSEGV, que solo puede usar
// operaciones async-signal-safe: por eso se preasigna (sin malloc) y usa un atómico y un
// semáforo. alignas(64) = una línea de caché por ranura, para evitar "false sharing".
struct alignas(64) FaultSlot {  // 64 B
    void* addr;
    uint32_t page_id;
    uint8_t access;
    std::atomic<uint8_t> in_use;  // se toma con compare-and-swap, sin locks
    int16_t result;
    int32_t tid;
    uint16_t next_waiter;
    uint16_t pad;
    sem_t done;  // el hilo que falló duerme aquí hasta que llegue la página
};

struct NodeInfo {  // 48 B, datos de un nodo del clúster
    uint16_t node_id;
    uint8_t state;
    uint8_t slot;
    uint32_t ipv4;
    uint16_t port_data, port_ctrl, port_hb, port_web;
    uint32_t mem_pages, free_pages;
    uint64_t joined_ms, last_hb_ms;
    uint8_t missed_hb;
    uint8_t pad[7];
};

// Desviación del diseño: el anexo A deja un `uint32_t pad1` al final, lo que lleva la estructura
// a 72 B por la alineación de uint64_t. Sin él quedan los 64 B previstos.
struct AllocRecord {  // 64 B
    uint32_t alloc_id;
    uint16_t owner_node;
    uint16_t pad0;
    int32_t owner_pid;
    uint32_t first_page;
    uint32_t n_pages;
    uint64_t size_bytes, created_ms;
    char name[24];
};

struct NameEntry {  // 56 B
    char name[32];
    uint32_t alloc_id;
    uint32_t first_page;
    uint64_t size_bytes;
    uint16_t owner_node;
    uint8_t pad[6];
};

static_assert(sizeof(PageEntry) == 16, "PageEntry must be 16 B");
static_assert(sizeof(DirEntry) == 24, "DirEntry must be 24 B");
static_assert(sizeof(FaultSlot) == 64, "FaultSlot must be 64 B");
static_assert(sizeof(NodeInfo) == 48, "NodeInfo must be 48 B");
static_assert(sizeof(HomeTxn) == 24, "HomeTxn must be 24 B");
static_assert(sizeof(QueuedReq) == 12, "QueuedReq must be 12 B");
static_assert(sizeof(AllocRecord) == 64, "AllocRecord must be 64 B");
static_assert(sizeof(NameEntry) == 56, "NameEntry must be 56 B");
