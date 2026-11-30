// Técnica de relajación sobre la DSM: cada celda interior se reemplaza por el promedio de sus
// cuatro vecinas hasta que ninguna cambie más que la precisión.
//
// Adaptado de src/shared_architecture/main.c de
// github.com/Adamouization/Relaxation-Technique-Parallel-Computing
// (licencia MIT, (c) 2018 Adam Jaamour; texto en apps/LICENSE-relaxation).
// Se mantiene: la regla de actualización de relaxation_runner(), los bordes fijos y el criterio
// de parada. Cambia:
//   - un "hilo" ahora es un nodo y cada uno relaja su propio bloque de filas;
//   - el arreglo son dos reservas con nombre y se usa doble buffer (Jacobi), así el resultado no
//     depende del orden de las actualizaciones y se puede comparar con una corrida secuencial;
//   - desaparecen los mutex por celda: una dsm_barrier por iteración separa las fases;
//   - rand() se reemplaza por un hash de (fila, columna).
//
// Uso: relax_dsm <dsm.conf> <dim> <precisión> <máx. iteraciones> <imprimir 0|1> <nodos>
// Se arranca una vez por nodo, primero el nodo 0.
#include <sys/time.h>
#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

#include "dsm.h"

namespace {

long dim, maxIter, numOfNodes;
double precision;
int me;
// Cuanto se queda vivo el cluster despues de terminar, para dar tiempo de ver nodes/stats/pages
// en la consola o la web antes de que el proceso salga solo (igual que idle_dsm, pero fijo).
constexpr int kPostRunWaitSec = 300;
double *gridA, *gridB;  // los dos buffers
double* diffs;  // una página por nodo y por paridad: su mayor cambio

constexpr size_t kPage = 4096;

// Sustituto determinista de (double)(rand() % 100): un valor en [0, 100) según (fila, columna).
double element(long i, long j) {
    uint64_t x = (static_cast<uint64_t>(i) << 32) ^ static_cast<uint64_t>(j);
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return static_cast<double>(x % 100);
}

void barrier(uint32_t id) {
    int rc = dsm_barrier(id, static_cast<uint16_t>(numOfNodes));
    if (rc != 0) {
        fprintf(stderr, "[node %d] barrier %u failed: %s\n", me, id, dsm_strerror(rc));
        exit(3);
    }
}

// Filas [start, end) de `rows` para el trabajador `id` de `workers`; los primeros reciben una
// menos cuando la división no es exacta (misma regla que mm_dsm).
void partition(long rows, long id, long workers, long& start, long& end) {
    long base = rows / workers, remainder = rows % workers;
    if (id < workers - remainder) {
        start = id * base;
        end = start + base;
    } else {
        start = id * base + id - workers + remainder;
        end = start + base + 1;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 7) {
        printf("USAGE: %s <dsm.conf> <dim> <precision> <max iterations> <print 0|1> <nodes>\n", argv[0]);
        return 1;
    }
    char* end;
    dim = strtol(argv[2], &end, 10);
    if (*end || dim < 3) { printf("Invalid dimension (at least 3).\n"); return 1; }
    precision = strtod(argv[3], &end);
    if (*end || precision <= 0) { printf("Invalid precision.\n"); return 1; }
    maxIter = strtol(argv[4], &end, 10);
    if (*end || maxIter < 1) { printf("Invalid number of iterations.\n"); return 1; }
    long printResults = strtol(argv[5], &end, 10);
    if (*end) { printf("Invalid print flag.\n"); return 1; }
    numOfNodes = strtol(argv[6], &end, 10);
    if (*end || numOfNodes < 1) { printf("Invalid number of nodes.\n"); return 1; }

    int rc = dsm_init(argv[1]);
    if (rc != 0) { fprintf(stderr, "dsm_init: %s\n", dsm_strerror(rc)); return 1; }
    me = dsm_node_id();
    if (me >= numOfNodes) { fprintf(stderr, "node id %d is outside the %ld nodes of this run\n", me, numOfNodes); dsm_shutdown(); return 2; }
    printf("[node %d] up, waiting for %ld nodes...\n", me, numOfNodes);
    while (dsm_num_nodes() < numOfNodes) usleep(100000);

    // Todos piden los mismos nombres; el primero los crea y el resto obtiene las mismas páginas.
    size_t grid_bytes = static_cast<size_t>(dim) * dim * sizeof(double);
    gridA = static_cast<double*>(dsm_alloc_named("relax_a", grid_bytes));
    gridB = static_cast<double*>(dsm_alloc_named("relax_b", grid_bytes));
    // Un valor por página para evitar "false sharing": si dos nodos escribieran en la misma página,
    // esta iría y vendría entre ellos aunque no compartan datos.
    diffs = static_cast<double*>(dsm_alloc_named("relax_diffs", 2 * numOfNodes * kPage));
    if (!gridA || !gridB || !diffs) {
        fprintf(stderr, "[node %d] cannot allocate the arrays: %s (raise node_memory or max_nodes in dsm.conf)\n", me,
                dsm_strerror(dsm_last_error()));
        dsm_shutdown();
        return 2;
    }

    // Cada nodo llena sus filas, bordes incluidos, en ambos buffers: el borde nunca cambia, así que
    // el buffer que no se está escribiendo también debe tenerlo.
    long s, e;
    partition(dim, me, numOfNodes, s, e);
    for (long i = s; i < e; i++)
        for (long j = 0; j < dim; j++) gridA[i * dim + j] = gridB[i * dim + j] = element(i, j);
    barrier(1);

    long is, ie;
    partition(dim - 2, me, numOfNodes, is, ie);  // filas interiores 1..dim-2
    printf("[node %d] interior rows %ld..%ld of %ld, grid %ldx%ld ready\n", me, is + 1, ie, dim - 2, dim, dim);

    // Iteraciones Jacobi. Se lee de `cur` y se escribe en `nxt`; una barrera por iteración impide
    // que alguien empiece la siguiente (que sobrescribe el `cur` anterior) mientras un vecino aún lo
    // lee. Cada nodo publica su mayor cambio en su propia página de `diffs`, alternando la paridad,
    // así leer los valores de todos nunca compite con la escritura de la iteración siguiente.
    double *cur = gridA, *nxt = gridB;
    const size_t per_page = kPage / sizeof(double);
    struct timeval t0, t1;
    gettimeofday(&t0, nullptr);
    long iter = 0;
    bool converged = false;
    while (iter < maxIter && !converged) {
        double local = 0;
        for (long i = is + 1; i <= ie; i++)
            for (long j = 1; j < dim - 1; j++) {
                double v = (cur[i * dim + j - 1] + cur[i * dim + j + 1] + cur[(i - 1) * dim + j] + cur[(i + 1) * dim + j]) / 4.0;
                double d = std::fabs(v - cur[i * dim + j]);
                if (d > local) local = d;
                nxt[i * dim + j] = v;
            }
        double* mine = diffs + (static_cast<size_t>(iter & 1) * numOfNodes + me) * per_page;
        *mine = local;
        barrier(10 + static_cast<uint32_t>(iter & 1));

        double global = 0;
        for (long n = 0; n < numOfNodes; n++) {
            double v = diffs[(static_cast<size_t>(iter & 1) * numOfNodes + n) * per_page];
            if (v > global) global = v;
        }
        converged = global < precision;
        std::swap(cur, nxt);
        iter++;
    }
    gettimeofday(&t1, nullptr);
    double elapsed = static_cast<double>(t1.tv_sec - t0.tv_sec) + static_cast<double>(t1.tv_usec - t0.tv_usec) / 1e6;
    printf("[node %d] %ld iterations (%s), time %f sec\n", me, iter, converged ? "converged" : "iteration limit", elapsed);

    // El nodo 0 repite las mismas iteraciones en un arreglo privado y compara cada celda: el cálculo
    // es determinista, así que los resultados deben ser idénticos.
    int ok = 1;
    if (me == 0) {
        std::vector<double> a(dim * dim), b(dim * dim);
        for (long i = 0; i < dim; i++)
            for (long j = 0; j < dim; j++) a[i * dim + j] = b[i * dim + j] = element(i, j);
        for (long it = 0; it < iter; it++) {
            for (long i = 1; i < dim - 1; i++)
                for (long j = 1; j < dim - 1; j++)
                    b[i * dim + j] = (a[i * dim + j - 1] + a[i * dim + j + 1] + a[(i - 1) * dim + j] + a[(i + 1) * dim + j]) / 4.0;
            a.swap(b);
        }
        long bad = 0;
        for (long i = 0; i < dim * dim; i++)
            if (a[i] != cur[i]) bad++;
        ok = bad == 0;
        printf("[node 0] verification against a sequential run (%ld cells): %s\n", dim * dim, ok ? "OK" : "FAIL");
        if (!ok) printf("[node 0] %ld cells differ\n", bad);
        if (printResults != 0)
            for (long i = 0; i < dim; i++) {
                for (long j = 0; j < dim; j++) printf("%9.4f", cur[i * dim + j]);
                printf("\n");
            }
    }
    barrier(3);  // nadie sale mientras el nodo 0 aún lee páginas de otros nodos
    printf("[node %d] %s\n", me, ok ? "RESULT: OK" : "RESULT: FAIL");
    // Solo si hay una terminal de verdad detrás: en un script (stdin redirigido) no tiene
    // sentido esperar, nadie va a escribir nada.
    if (isatty(STDIN_FILENO)) {
        printf("[node %d] cluster sigue vivo %d s para inspeccionar (consola: nodes, stats "
               "global, pages global, allocs...); 'quit' para salir antes\n",
               me, kPostRunWaitSec);
        fflush(stdout);
        for (int t = 0; t < kPostRunWaitSec; t++) sleep(1);
    }
    dsm_shutdown();
    return ok ? 0 : 1;
}
