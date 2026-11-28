// Transporte TCP de KADP (sección 6.1). Cada instancia de Network tiene un puerto de escucha y
// todas las conexiones que lo usan. Quien la usa (membresía, pager, directorio) registra un
// manejador por clase de mensaje y recibe una Connection para responder, o habla primero con
// connect_to(). Este módulo no sabe de node_id: asociar nodo y conexión es tarea del que llama,
// porque esa asociación solo existe después del JOIN.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol.h"

// TCP es un flujo de bytes: un read/write puede transferir solo una parte, así que se repite.
// Ambas devuelven false si hay error o el otro lado cierra antes de terminar.
bool send_all(int fd, const void* data, size_t len);
bool recv_all(int fd, void* data, size_t len);

// Un socket persistente hacia otro nodo. send_lock es un mutex que serializa el mensaje completo
// (cabecera + datos) para que dos hilos no intercalen sus bytes (sección 4.1).
struct Connection {
    int fd;
    std::mutex send_lock;
    std::atomic<bool> closed{false};
    std::string peer_ip;
    uint16_t peer_port = 0;

    explicit Connection(int socket_fd) : fd(socket_fd) {}
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // Idempotente: se puede llamar desde un fallo de send(), desde el hilo listener y desde el
    // destructor sin hacer close() dos veces sobre el mismo descriptor de archivo.
    void close_now();
};

class Network {
public:
    // Se invoca en el hilo listener para cada mensaje cuya msg_class() sea `cls`.
    // `conn` es la conexión por la que llegó; enviar por ella reutiliza el mismo socket.
    using Handler = std::function<void(const std::shared_ptr<Connection>& conn, const Header& h,
                                        const uint8_t* payload)>;

    Network() = default;
    ~Network() { stop(); }
    Network(const Network&) = delete;
    Network& operator=(const Network&) = delete;

    // bind + listen. port = 0 deja que el SO elija uno (lo usan las pruebas); listening_port()
    // devuelve el real. Debe llamarse antes de start() si el nodo va a aceptar conexiones.
    int listen(uint16_t port);
    uint16_t listening_port() const { return bound_port_; }

    // Conecta a ip:port (IPv4 o un nombre que resuelva a una). Bloquea como máximo timeout_ms.
    // Devuelve nullptr si falla; si tiene éxito la conexión ya queda registrada.
    std::shared_ptr<Connection> connect_to(const std::string& ip, uint16_t port, uint32_t timeout_ms);

    // Registra (o reemplaza) el manejador de una clase de mensaje (type >> 4, de 0x0 a 0xF).
    void set_handler(uint8_t cls, Handler handler);

    // Arma la trama y la envía bajo conn->send_lock. DSM_ENET cierra la conexión (el listener deja de
    // vigilarla en la siguiente vuelta); DSM_EINVAL si los datos son inválidos (ver frame_build).
    // Se puede llamar desde dentro de un Handler.
    int send(const std::shared_ptr<Connection>& conn, Header h, const void* payload, size_t len);

    // Arranca el hilo listener: acepta nodos y atiende todas las conexiones abiertas con un solo
    // ciclo poll() (multiplexación de E/S: un hilo en vez de uno por socket).
    // DSM_EINVAL si ya estaba arrancado.
    int start();
    void stop();

    // Bytes de tramas (con cabecera) que pasaron por estos sockets, para dsm_stats_t.
    uint64_t bytes_sent() const { return bytes_sent_.load(); }
    uint64_t bytes_received() const { return bytes_received_.load(); }

private:
    void run();
    void accept_one();
    bool service(const std::shared_ptr<Connection>& conn);  // false => descartar la conexión

    int listen_fd_ = -1;
    uint16_t bound_port_ = 0;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> bytes_sent_{0}, bytes_received_{0};  // atómicos: varios hilos suman sin necesitar un mutex

    std::mutex conns_lock_;
    std::vector<std::shared_ptr<Connection>> conns_;

    std::mutex handlers_lock_;
    Handler handlers_[16];
};
