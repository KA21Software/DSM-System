#include "stats.h"

// Instancia única; en C++11 la inicialización de un static local es segura entre hilos.
Counters& counters() {
    static Counters c;
    return c;
}
