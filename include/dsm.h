// API pública de KADP-DSM. Es el único encabezado que incluye una aplicación.
// DSM (memoria compartida distribuida): varios procesos, incluso en máquinas distintas, ven
// un mismo espacio de direcciones y la biblioteca mueve las páginas por la red cuando se usan.
//
// Los nombres siguen al prototipo E2 (dsm_shutdown, dsm_num_nodes, int dsm_node_id); E3 solo
// agrega funciones. Las que devuelven int dan DSM_OK (0) o un código DSM_E* negativo
// (ver dsm_strerror). Las que devuelven puntero dan NULL si fallan y dejan el código en
// dsm_last_error().
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Códigos de error (tabla 6.6 del diseño), compartidos con el protocolo de red.
enum {
    DSM_OK = 0, DSM_EINVAL = -1, DSM_ENOMEM = -2, DSM_EEXIST = -3, DSM_ENOTFOUND = -4,
    DSM_ENODEDOWN = -5, DSM_ETIMEOUT = -6, DSM_ENET = -7, DSM_ECONFIG = -8, DSM_ENOTINIT = -9,
    DSM_EFULL = -10, DSM_EPROTO = -11, DSM_ENOTALLOC = -12
};

// Estadísticas de un nodo. Un "fallo de página" ocurre al tocar una página sin permiso:
// el hardware avisa al kernel y este entrega SIGSEGV al proceso, donde la atiende el DSM.
typedef struct {
    uint16_t node_id, n_nodes_alive;
    uint32_t pages_home_total, pages_home_used;
    uint32_t pages_cached_s, pages_cached_m;
    uint64_t faults_read, faults_write;
    uint64_t pages_sent, pages_received;
    uint64_t invalidations_sent, invalidations_received;
    uint64_t bytes_sent, bytes_received;
    uint32_t avg_fault_us, max_fault_us;  // tiempo en resolver un fallo de página
} dsm_stats_t;  // 96 bytes

// Lee el archivo INI, reserva el espacio compartido, se une al clúster (o lo funda) y arranca
// los hilos del nodo. Los hilos comparten la memoria del proceso, por eso internamente se
// sincronizan con mutex y semáforos. Si stdin es una terminal (o DSM_CONSOLE=1) corre además
// la consola de la sección 10 del diseño.
int dsm_init(const char* conf_path);

// Avisa al clúster que el nodo se va y libera todo. Llamar después de una barrera final: las
// páginas cuyo home es este nodo desaparecen con él. Es seguro aunque dsm_init haya fallado.
int dsm_shutdown(void);

int dsm_node_id(void);  // 0..max_nodes-1, o error negativo antes de dsm_init
int dsm_num_nodes(void);  // nodos que este nodo ve como ALIVE o SUSPECT

// Inicio del rango cuyo home es `node` (misma dirección en todos los nodos), o NULL.
void* dsm_home_base(int node);
size_t dsm_home_size(void);  // bytes por nodo
size_t dsm_space_size(void);  // bytes de todo el espacio compartido (max_nodes * node_memory)

// Bloque de páginas contiguas, alineado y lleno de ceros; el puntero sirve en cualquier nodo.
// Puede cruzar los rangos de varios nodos. Errores: DSM_EINVAL (tamaño 0), DSM_ENOMEM, DSM_ENODEDOWN.
void* dsm_alloc(size_t size);
// Crea el bloque y su nombre (máx. 31 caracteres), o devuelve el que ya existe con ese nombre si
// tiene el mismo tamaño (DSM_EEXIST si difiere). Todos los nodos pueden llamarla.
void* dsm_alloc_named(const char* name, size_t size);
void* dsm_lookup(const char* name, size_t* size_out);  // DSM_ENOTFOUND si no existe
int dsm_free(void* ptr);  // ptr debe ser lo que devolvió dsm_alloc

// Exclusión mutua y puntos de encuentro distribuidos, administrados por el coordinador.
// Un lock protege una sección crítica (solo un nodo dentro a la vez); una barrera detiene a
// cada participante hasta que lleguen todos. Aquí viajan por mensajes porque un mutex de
// pthreads normal solo sirve dentro de una misma máquina.
int dsm_lock(uint32_t lock_id);
int dsm_unlock(uint32_t lock_id);
int dsm_barrier(uint32_t barrier_id, uint16_t n_participants);

int dsm_get_stats(dsm_stats_t* out);
int dsm_get_node_stats(uint16_t node_id, dsm_stats_t* out);
int dsm_get_global_stats(dsm_stats_t* out);  // suma de los nodos vivos

int dsm_last_error(void);  // del hilo que llama
const char* dsm_strerror(int status);

#ifdef __cplusplus
}
#endif
