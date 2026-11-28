// Servidor HTTP/1.0 mínimo para ver en HTML los comandos de consola (sección 10.3). Un solo
// hilo, una petición a la vez, sin bibliotecas: convierte la ruta en un comando de consola y
// envuelve el texto en una página que se recarga cada 2 segundos.
#pragma once
#include <atomic>
#include <thread>

#include "query.h"

class Web {
public:
    explicit Web(Query& query) : query_(query) {}
    ~Web() { stop(); }
    // False si no se puede abrir el puerto (el nodo sigue funcionando sin la página).
    bool start(uint16_t port);
    void stop();

private:
    void loop();
    void serve(int fd);

    Query& query_;
    int listen_fd_ = -1;
    std::thread thread_;
    std::atomic<bool> running_{false};
};
