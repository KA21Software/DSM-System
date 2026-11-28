// Formato de red KADP (sección 6.2): cabecera de 40 bytes, enteros en big-endian y checksum
// Fletcher-32 de los datos. Todo se serializa campo por campo; nunca se copia un struct crudo,
// porque el relleno del compilador (y el orden de bytes) podría cambiar el formato.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "kadp_types.h"

constexpr size_t KADP_MAX_PAYLOAD = 65536;
constexpr uint16_t NODE_NONE = 0xFFFF;  // src_node de un nodo que aún no tiene ID
constexpr uint16_t NODE_ALL = 0xFFFF;  // dst_node que significa "todos los nodos"

// Cabecera ya decodificada. NO es el formato en la red; usar las funciones de abajo.
struct Header {
    uint8_t type = 0;  // kadp_type: clase en el nibble alto, código en el bajo
    uint16_t flags = 0;  // bits de kadp_flags
    uint16_t src_node = NODE_NONE;
    uint16_t dst_node = NODE_ALL;
    uint32_t seq = 0;  // la respuesta repite el seq de su petición
    uint32_t page_id = 0;
    uint32_t page_version = 0;
    uint32_t payload_len = 0;
    uint32_t checksum = 0;  // Fletcher-32 de los datos, 0 si no hay
    int16_t status = 0;  // 0 o un código DSM_E* en respuestas
    // magic y version no se guardan: encode escribe siempre los actuales y decode rechaza otros.
};

inline uint8_t msg_class(uint8_t type) { return type >> 4; }  // por esto enruta el listener

// Fletcher-32 sobre palabras de 16 bits (un byte impar final se rellena con cero). Vacío da 0.
uint32_t fletcher32(const void* data, size_t len);

// Escribe exactamente KADP_HDR_LEN bytes. Los 6 reservados van en cero.
void header_encode(const Header& h, uint8_t out[KADP_HDR_LEN]);

// DSM_OK, o DSM_EPROTO si magic o version están mal o payload_len > KADP_MAX_PAYLOAD.
// Ante DSM_EPROTO hay que cerrar la conexión (ya no se sabe dónde empieza cada trama).
int header_decode(const uint8_t in[KADP_HDR_LEN], Header& out);

// Arma el mensaje completo: calcula payload_len y checksum y agrega los datos.
// DSM_EINVAL si son demasiado grandes, o nulos con largo distinto de cero.
int frame_build(Header h, const void* payload, size_t len, std::vector<uint8_t>& out);

// Compara los datos recibidos con h.payload_len y h.checksum. DSM_EPROTO si no coinciden
// (el receptor responde KADP_ERROR(DSM_EPROTO) y el emisor reintenta).
int payload_verify(const Header& h, const void* payload);

// Escritor/lector big-endian para los datos. El lector nunca se pasa del final: si falta
// espacio devuelve 0 y ok() queda en false; basta revisar ok() tras un grupo de lecturas.
class ByteWriter {
public:
    explicit ByteWriter(std::vector<uint8_t>& buf) : buf_(buf) {}
    void u8(uint8_t v) { buf_.push_back(v); }
    void u16(uint16_t v) { u8(v >> 8); u8(v & 0xFF); }
    void u32(uint32_t v) { u16(v >> 16); u16(v & 0xFFFF); }
    void u64(uint64_t v) { u32(static_cast<uint32_t>(v >> 32)); u32(static_cast<uint32_t>(v)); }
    void bytes(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        buf_.insert(buf_.end(), b, b + n);
    }

private:
    std::vector<uint8_t>& buf_;
};

class ByteReader {
public:
    ByteReader(const void* p, size_t n) : p_(static_cast<const uint8_t*>(p)), n_(n) {}
    uint8_t u8() { return static_cast<uint8_t>(be(1)); }
    uint16_t u16() { return static_cast<uint16_t>(be(2)); }
    uint32_t u32() { return static_cast<uint32_t>(be(4)); }
    uint64_t u64() { return be(8); }
    bool bytes(void* dst, size_t n);
    bool ok() const { return ok_; }
    size_t remaining() const { return n_ - pos_; }

private:
    bool take(size_t n) {
        if (!ok_ || n > n_ - pos_) { ok_ = false; return false; }
        pos_ += n;
        return true;
    }
    // Todo o nada: una lectura que no cabe completa no consume nada y devuelve 0.
    uint64_t be(size_t n) {
        if (!take(n)) return 0;
        uint64_t v = 0;
        for (size_t i = n; i > 0; i--) v = v << 8 | p_[pos_ - i];
        return v;
    }
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
    bool ok_ = true;
};
