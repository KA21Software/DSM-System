// Espacio de direcciones compartido de un nodo (secciones 2.5 y 3.1 a 3.3 del diseño).
//
// Memoria virtual: un mismo archivo en RAM (memfd) se mapea dos veces, o sea dos rangos de
// direcciones virtuales que apuntan a las mismas páginas físicas:
//   vista de usuario  en base_address, con permisos según el estado MSI de cada página; es la
//                     única que ve la aplicación.
//   vista de sistema  donde elija el kernel, siempre lectura/escritura; la única que usa el
//                     código del DSM para copiar contenido.
// Una página que llega por la red se copia por la vista de sistema y luego se habilita en la
// de usuario con un solo mprotect, así ningún hilo puede verla copiada a medias.
#pragma once
#include <cstdint>
#include <mutex>
#include <vector>

#include "config.h"
#include "kadp_structs.h"
#include "kadp_types.h"

class Memory {
public:
    // Lock striping: 256 mutex repartidos entre todas las páginas. Es un punto medio entre un
    // solo lock global (mucha contención) y uno por página (demasiada memoria).
    static constexpr uint32_t kLockStripes = 256;

    Memory() = default;
    ~Memory() { shutdown(); }
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    // Reserva max_nodes * node_memory bytes. Devuelve DSM_OK; DSM_ECONFIG si base_address ya está
    // mapeada (EEXIST); DSM_ENOMEM ante otro fallo del sistema; DSM_EINVAL si ya estaba
    // inicializada.
    int init(const Config& cfg);
    void shutdown();
    bool ready() const { return fd_ >= 0; }

    // Aritmética de direcciones. contains() y page_of() no usan locks, reservas ni libc, así que se
    // pueden llamar desde el manejador de SIGSEGV una vez que init() terminó.
    bool contains(const void* addr) const {
        uintptr_t a = reinterpret_cast<uintptr_t>(addr);
        uintptr_t b = reinterpret_cast<uintptr_t>(user_);
        return a >= b && a - b < size_;
    }
    page_id_t page_of(const void* addr) const {
        return static_cast<page_id_t>((reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(user_)) / page_size_);
    }

    // El home de una página se calcula, nunca se busca (sección 3.2).
    node_id_t home_of(page_id_t p) const { return static_cast<node_id_t>(p / pages_per_node_); }
    uint32_t offset_of(page_id_t p) const { return p % pages_per_node_; }
    page_id_t first_page_of(node_id_t n) const { return static_cast<page_id_t>(n) * pages_per_node_; }

    uint32_t page_size() const { return page_size_; }
    uint32_t pages_per_node() const { return pages_per_node_; }
    uint32_t total_pages() const { return total_pages_; }
    bool valid_page(page_id_t p) const { return p < total_pages_; }

    // Direcciones de una página. La aplicación solo recibe user_addr().
    void* user_addr(page_id_t p) const { return user_ + static_cast<size_t>(p) * page_size_; }
    void* sys_addr(page_id_t p) const { return sys_ + static_cast<size_t>(p) * page_size_; }

    // Pone los permisos de la vista de usuario según MSI: I -> ninguno, S -> leer, M -> leer/escribir.
    // Los permisos los hace cumplir la MMU, por página. Los estados transitorios no van aquí.
    int apply_prot(page_id_t p, page_state_t st);

    // Copia una página a la vista de sistema y luego la habilita con un mprotect.
    int install_page(page_id_t p, const void* data, page_state_t st);
    // Copia una página solo a la vista de sistema, sin cambiar permisos de usuario.
    // Es lo que hace el home con una página que le devuelve su dueño.
    int store_page(page_id_t p, const void* data);
    // Copia una página desde la vista de sistema (lo que el home o el dueño envían por la red).
    int copy_out(page_id_t p, void* dst) const;

    // Tabla de páginas local (sección 3.3). Se usa la entrada con page_lock(p) tomado.
    PageEntry& entry(page_id_t p) { return table_[p]; }
    std::mutex& page_lock(page_id_t p) { return locks_[p % kLockStripes]; }

    // Marca las páginas del rango del nodo n como propias (una vez, al recibir el ID).
    void activate_home_range(node_id_t n);

private:
    int fd_ = -1;
    uint8_t* user_ = nullptr;
    uint8_t* sys_ = nullptr;
    size_t size_ = 0;
    uint32_t page_size_ = 0;
    uint32_t pages_per_node_ = 0;
    uint32_t total_pages_ = 0;
    std::vector<PageEntry> table_;
    std::mutex locks_[kLockStripes];
};
