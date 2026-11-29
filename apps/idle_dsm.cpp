// Un nodo que solo permanece en el clúster, para demostrar la consola, la membresía (un nodo
// que muere o sale) y la liberación de locks cuando un nodo muere.
//
// Uso: idle_dsm <dsm.conf> <segundos> [plain|holder|alloc|waiter]
//   plain   solo se queda (por defecto)
//   holder  toma dsm_lock(5) y lo conserva hasta salir o ser matado
//   alloc   crea el bloque con nombre "demo" (5000 bytes) y escribe en él
//   waiter  a los 2 s pide dsm_lock(5); imprime "GOT LOCK" cuando lo consigue
// Con una terminal en stdin (o DSM_CONSOLE=1) están disponibles los comandos de consola.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "dsm.h"

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <dsm.conf> <seconds> [plain|holder|waiter]\n", argv[0]);
        return 1;
    }
    const char* role = argc > 3 ? argv[3] : "plain";
    if (dsm_init(argv[1]) != 0) return 1;
    int me = dsm_node_id();
    printf("[node %d] up (%s)\n", me, role);
    fflush(stdout);

    // Prueba de exclusión mutua distribuida: holder retiene el lock y waiter queda bloqueado.
    if (!strcmp(role, "holder")) {
        int rc = dsm_lock(5);
        printf("[node %d] holder: lock 5 -> %s\n", me, dsm_strerror(rc));
        fflush(stdout);
    }
    if (!strcmp(role, "alloc")) {
        char* p = static_cast<char*>(dsm_alloc_named("demo", 5000));
        if (p) strcpy(p, "hello from the DSM");
        printf("[node %d] alloc: demo at %p\n", me, static_cast<void*>(p));
        fflush(stdout);
    }
    if (!strcmp(role, "waiter")) {
        sleep(2);
        int rc = dsm_lock(5);
        printf("[node %d] waiter: %s\n", me, rc == 0 ? "GOT LOCK" : dsm_strerror(rc));
        fflush(stdout);
    }
    for (int t = 0; t < atoi(argv[2]); t++) sleep(1);
    dsm_shutdown();
    printf("[node %d] bye\n", me);
    return 0;
}
