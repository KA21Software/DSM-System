#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // REG_ERR (ucontext_t.uc_mcontext.gregs) es extensión de glibc/x86-64
#endif

#include "pager.h"

#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

#include "log.h"
#include "stats.h"

namespace {

// sigaction() es por proceso y el manejador de señales es una función C sin `this`: llega al
// único Pager activo por este puntero atómico. Lo fijan/borran start()/stop(), siempre antes de
// que el manejador pueda ejecutarse.
std::atomic<Pager*> g_pager{nullptr};

// Punto de entrada de la señal SIGSEGV. El kernel interrumpe al hilo que accedió a memoria sin
// permiso y ejecuta esta función en ese mismo hilo.
void segv_trampoline(int sig, siginfo_t* info, void* ucontext) {
    Pager* p = g_pager.load();
    if (p) p->handle_segv(sig, info, ucontext);
}

uint64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

uint64_t now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

bool is_transitional(uint8_t state) { return state == IS_P || state == IM_P || state == SM_P; }

bool access_satisfied(uint8_t state, access_t access) {
    return access == ACC_WRITE ? state == M : (state == S || state == M);
}

}  // namespace

Pager::Pager(Memory& mem, Network& data_net) : mem_(mem), data_net_(data_net) {}

Pager::~Pager() { stop(); }

// Instala el manejador de SIGSEGV, crea los semáforos y arranca el hilo pager.
// Un semáforo es un contador: sem_post lo incrementa (avisa) y sem_wait lo decrementa,
// durmiendo al hilo si está en cero. Se usan en vez de mutex/variables de condición porque
// sem_post y sem_wait sí se pueden usar desde un manejador de señales (en la práctica).
int Pager::start() {
    Pager* expected = nullptr;
    if (!g_pager.compare_exchange_strong(expected, this)) return DSM_EINVAL;

    // Un semáforo por ranura (el hilo que falló espera ahí a que se resuelva su página)...
    for (int i = 0; i < kQueueSize; i++) {
        faults_[i].in_use.store(0);
        dispatched_[i].store(0);
        fault_started_ms_[i] = 0;
        if (sem_init(&faults_[i].done, 0, 0) != 0) {
            LOG_ERROR("sem_init(faults_[%d].done) failed: %s", i, strerror(errno));
            for (int j = 0; j < i; j++) sem_destroy(&faults_[j].done);
            g_pager.store(nullptr);
            return DSM_EINVAL;
        }
    }
    // ...y uno global para despertar al hilo pager cuando hay un fallo nuevo. El 0 del segundo
    // argumento indica que el semáforo es entre hilos de un proceso; el tercero es su valor inicial.
    if (sem_init(&pager_sem_, 0, 0) != 0) {
        LOG_ERROR("sem_init(pager_sem_) failed: %s", strerror(errno));
        for (int i = 0; i < kQueueSize; i++) sem_destroy(&faults_[i].done);
        g_pager.store(nullptr);
        return DSM_EINVAL;
    }

    // SA_SIGINFO entrega la dirección que falló y el contexto del procesador al manejador.
    struct sigaction sa{};
    sa.sa_flags = SA_SIGINFO;
    sa.sa_sigaction = &segv_trampoline;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &prev_sigaction_) != 0) {
        LOG_ERROR("sigaction(SIGSEGV) failed: %s", strerror(errno));
        sem_destroy(&pager_sem_);
        for (int i = 0; i < kQueueSize; i++) sem_destroy(&faults_[i].done);
        g_pager.store(nullptr);
        return DSM_EINVAL;
    }

    running_ = true;
    thread_ = std::thread(&Pager::pager_thread_loop, this);
    LOG_INFO("pager started (queue size %d, request_timeout_ms %u)", kQueueSize, request_timeout_ms_);
    return DSM_OK;
}

void Pager::stop() {
    if (g_pager.load() != this) return;  // nunca arrancó o ya se detuvo

    sigaction(SIGSEGV, &prev_sigaction_, nullptr);  // restaura la acción anterior
    g_pager.store(nullptr);  // desde aquí ningún fallo puede encontrarnos

    running_ = false;
    if (thread_.joinable()) thread_.join();  // espera a que el hilo pager termine

    sem_destroy(&pager_sem_);
    for (int i = 0; i < kQueueSize; i++) sem_destroy(&faults_[i].done);
}

// ---- Sección async-signal-safe: solo handle_segv y acquire_fault_slot. Una señal puede
// interrumpir al hilo en cualquier punto (incluso dentro de malloc con su lock tomado), así que
// aquí no se puede usar malloc/new, printf/cout, mutex ni contenedores std:: que reserven.

int Pager::acquire_fault_slot() {
    // Compare-and-swap: operación atómica que toma la ranura solo si está libre. Permite que
    // varios hilos compitan sin locks.
    for (int i = 0; i < kQueueSize; i++) {
        uint8_t expected = 0;
        if (faults_[i].in_use.compare_exchange_strong(expected, 1)) return i;
    }
    return -1;
}

void Pager::handle_segv(int sig, siginfo_t* info, void* ucontext) {
    if (!mem_.contains(info->si_addr)) {
        // Fuera de nuestro rango: es un error real de la aplicación. Se restaura la acción por defecto
        // y se relanza la señal para que ocurra el segfault normal.
        struct sigaction def{};
        def.sa_handler = SIG_DFL;
        sigemptyset(&def.sa_mask);
        sigaction(sig, &def, nullptr);
        raise(sig);
        return;
    }

    page_id_t page = mem_.page_of(info->si_addr);
    ucontext_t* uc = static_cast<ucontext_t*>(ucontext);
    bool is_write = (uc->uc_mcontext.gregs[REG_ERR] & 0x2) != 0;  // bit 1 del código de error: 1 = escritura

    int slot = acquire_fault_slot();
    if (slot < 0) {
        // Se agotó la cola preasignada (64 ranuras). Agrandarla requeriría malloc, que aquí no se
        // permite. Límite documentado (diseño 5.4). write() es async-signal-safe; printf no.
        const char msg[] = "pager: fault queue full, aborting\n";
        write(STDERR_FILENO, msg, sizeof msg - 1);
        abort();
    }

    FaultSlot& fs = faults_[slot];
    fs.addr = info->si_addr;
    fs.page_id = page;
    fs.access = is_write ? ACC_WRITE : ACC_READ;
    fs.tid = static_cast<int32_t>(syscall(SYS_gettid));
    fs.result = 0;

    // El hilo despierta al pager (sem_post) y se duerme hasta que la página esté lista
    // (sem_wait). Si otra señal lo interrumpe (EINTR), vuelve a esperar.
    sem_post(&pager_sem_);
    while (sem_wait(&fs.done) != 0 && errno == EINTR) {}

    // Leer fs.result antes de soltar la ranura: el retorno de sem_wait garantiza (happens-before)
    // que se ve lo que escribió el hilo pager/listener, pero solo mientras la ranura sea nuestra.
    int16_t result = fs.result;
    dispatched_[slot].store(0);
    fs.in_use.store(0);

    if (result != 0) {
        // Solo textos fijos: aquí nada más se permite write().
        const char generic[] = "pager: fault could not be resolved, aborting\n";
        const char down[] = "pager: DSM_ENODEDOWN: the node that holds this page is gone, aborting\n";
        const char notalloc[] = "pager: DSM_ENOTALLOC: access to a page that is not allocated, aborting\n";
        const char timeout[] = "pager: DSM_ETIMEOUT: no answer for this page, aborting\n";
        if (result == DSM_ENODEDOWN) write(STDERR_FILENO, down, sizeof down - 1);
        else if (result == DSM_ENOTALLOC) write(STDERR_FILENO, notalloc, sizeof notalloc - 1);
        else if (result == DSM_ETIMEOUT) write(STDERR_FILENO, timeout, sizeof timeout - 1);
        else write(STDERR_FILENO, generic, sizeof generic - 1);
        abort();
    }
    // Al retornar se reintenta la instrucción que falló, que ahora sí tiene el permiso.
}

// ---- Todo lo siguiente corre en el hilo pager o en el listener de red: aquí los mutex y
// contenedores std:: normales están permitidos.

// Hilo consumidor: duerme en el semáforo hasta que un fallo (productor) lo despierte.
void Pager::pager_thread_loop() {
    while (running_.load()) {
        timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100'000'000;  // rebanadas de 100 ms: limitan cuánto tarda en notar stop()
        if (ts.tv_nsec >= 1'000'000'000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1'000'000'000;
        }
        sem_timedwait(&pager_sem_, &ts);  // un fallo nuevo o solo el tic; en ambos casos se revisa

        for (int i = 0; i < kQueueSize; i++) {
            uint8_t expected = 0;
            if (faults_[i].in_use.load() && dispatched_[i].compare_exchange_strong(expected, 1)) {
                fault_started_ms_[i] = now_ms();
                fault_started_us_[i] = now_us();
                handle_fault(i);
            }
        }
        sweep_timeouts();
    }
}

// Decide qué hacer con un fallo: resolverlo ya, esperar una petición en curso o pedir la página.
void Pager::handle_fault(int slot_idx) {
    FaultSlot& fs = faults_[slot_idx];
    page_id_t page = fs.page_id;
    access_t access = static_cast<access_t>(fs.access);
    node_id_t home = NODE_NONE;
    bool must_send = false;
    counters().add(access == ACC_WRITE ? counters().faults_write : counters().faults_read);

    {
        std::lock_guard<std::mutex> lk(mem_.page_lock(page));
        PageEntry& entry = mem_.entry(page);

        if (access_satisfied(entry.state, access)) {
            resolve_slot(slot_idx, DSM_OK);
            return;
        }
        if (entry.flags & PG_LOST) {  // su home murió: no hay a quién preguntar
            resolve_slot(slot_idx, DSM_ENODEDOWN);
            return;
        }

        // Encadena este hilo en la lista de esperadores de la página.
        fs.next_waiter = entry.waiters_head;
        entry.waiters_head = static_cast<uint16_t>(slot_idx);

        if (!is_transitional(entry.state)) {
            // Una petición por página por nodo, aunque fallen muchos hilos locales (sección 4.4): solo el
            // primer esperador de un estado I o S envía.
            entry.state = (access == ACC_WRITE) ? (entry.state == S ? SM_P : IM_P) : IS_P;
            home = mem_.home_of(page);
            must_send = true;
        }
    }

    // Se envía fuera del lock: conectar con el home puede bloquear un rato y esa espera no debe
    // frenar a otras páginas que comparten el mismo mutex. Nunca esperar la red con un lock tomado.
    if (must_send && !send_page_request(home, page, access)) fail_page(page, DSM_ENODEDOWN);
}

// La petición nunca salió de este nodo (no hay ruta al home): despertar a todos los que esperan.
void Pager::fail_page(page_id_t page, int status) {
    std::lock_guard<std::mutex> lk(mem_.page_lock(page));
    PageEntry& entry = mem_.entry(page);
    if (!is_transitional(entry.state)) return;
    entry.state = I;
    uint16_t w = entry.waiters_head;
    entry.waiters_head = NO_WAITER;
    while (w != NO_WAITER) {
        uint16_t next = faults_[w].next_waiter;
        resolve_slot(w, status);
        w = next;
    }
}

void Pager::on_node_down(node_id_t node) {
    page_id_t first = mem_.first_page_of(node);
    for (page_id_t p = first; p < first + mem_.pages_per_node() && p < mem_.total_pages(); p++) {
        std::lock_guard<std::mutex> lk(mem_.page_lock(p));
        PageEntry& entry = mem_.entry(p);
        entry.flags |= PG_LOST;
        if (entry.state == S || entry.state == M) {
            mem_.apply_prot(p, I);
            entry.state = I;
        } else if (is_transitional(entry.state)) {
            entry.state = I;
            uint16_t w = entry.waiters_head;
            entry.waiters_head = NO_WAITER;
            while (w != NO_WAITER) {
                uint16_t next = faults_[w].next_waiter;
                resolve_slot(w, DSM_ENODEDOWN);
                w = next;
            }
        }
    }
}

// sem_post despierta exactamente al hilo que espera en esa ranura.
void Pager::resolve_slot(int slot, int status) {
    if (status == DSM_OK && fault_started_us_[slot]) counters().note_fault_latency(now_us() - fault_started_us_[slot]);
    faults_[slot].result = static_cast<int16_t>(status);
    sem_post(&faults_[slot].done);
}

void Pager::unlink_waiter(PageEntry& entry, uint16_t slot) {
    uint16_t* link = &entry.waiters_head;
    while (*link != NO_WAITER) {
        if (*link == slot) {
            *link = faults_[slot].next_waiter;
            return;
        }
        link = &faults_[*link].next_waiter;
    }
}

void Pager::sweep_timeouts() {  // evita que un hilo quede dormido para siempre
    uint64_t now = now_ms();
    for (int i = 0; i < kQueueSize; i++) {
        if (!faults_[i].in_use.load() || !dispatched_[i].load()) continue;
        if (now - fault_started_ms_[i] < request_timeout_ms_) continue;

        page_id_t page = faults_[i].page_id;
        std::lock_guard<std::mutex> lk(mem_.page_lock(page));
        PageEntry& entry = mem_.entry(page);
        unlink_waiter(entry, static_cast<uint16_t>(i));
        // Si ya nadie espera, un fallo futuro puede reintentar con un PAGE_REQUEST nuevo en vez de
        // quedar atascado en un estado transitorio (E2 no tiene reintento automático; ver
        // request_timeout_ms_ en pager.h).
        if (entry.waiters_head == NO_WAITER) entry.state = I;
        resolve_slot(i, DSM_ETIMEOUT);
    }
}

std::shared_ptr<Connection> Pager::data_connection(node_id_t home) {
    {
        std::lock_guard<std::mutex> lk(conn_lock_);
        if (home < data_conn_.size() && data_conn_[home] && !data_conn_[home]->closed.load()) return data_conn_[home];
    }
    std::string ip;
    uint16_t port;
    if (!home_lookup_ || !home_lookup_(home, ip, port)) return nullptr;

    auto conn = data_net_.connect_to(ip, port, request_timeout_ms_);
    if (!conn) return nullptr;
    std::lock_guard<std::mutex> lk(conn_lock_);
    if (static_cast<size_t>(home) >= data_conn_.size()) data_conn_.resize(home + 1);
    data_conn_[home] = conn;
    return conn;
}

bool Pager::send_page_request(node_id_t home, page_id_t page, access_t access) {
    auto conn = data_connection(home);
    if (!conn) return false;  // sin ruta al home: caído o inalcanzable

    Header h;
    h.type = PAGE_REQUEST;
    h.page_id = page;
    h.flags = (access == ACC_WRITE) ? F_ACCESS_WRITE : 0;
    h.src_node = my_node_id_;
    return data_net_.send(conn, h, nullptr, 0) == DSM_OK;
}

// Llegó la respuesta del home: instalar la página y despertar a los hilos que la esperaban.
void Pager::complete_grant(page_id_t page, version_t version, page_state_t granted, const uint8_t* data) {
    std::lock_guard<std::mutex> lk(mem_.page_lock(page));
    PageEntry& entry = mem_.entry(page);
    if (version < entry.version) return;  // respuesta atrasada o duplicada (sección 6.2): se descarta

    if (data) mem_.install_page(page, data, granted);  // PAGE_DATA: copiar bytes y luego un mprotect
    else mem_.apply_prot(page, granted);  // UPGRADE_ACK: la copia en S ya tiene los bytes
    entry.state = granted;
    entry.version = version;

    uint16_t w = entry.waiters_head;
    entry.waiters_head = NO_WAITER;
    while (w != NO_WAITER) {
        uint16_t next = faults_[w].next_waiter;
        resolve_slot(w, DSM_OK);
        w = next;
    }
}

void Pager::on_page_data(const Header& h, const uint8_t* payload) {
    counters().add(counters().pages_received);
    page_state_t granted = (h.flags & F_GRANT_M) ? M : S;
    complete_grant(h.page_id, h.page_version, granted, payload);
}

void Pager::on_upgrade_ack(const Header& h) { complete_grant(h.page_id, h.page_version, M, nullptr); }

void Pager::on_invalidate(const std::shared_ptr<Connection>& conn, const Header& h) {
    page_id_t page = h.page_id;
    counters().add(counters().invalidations_received);
    {
        std::lock_guard<std::mutex> lk(mem_.page_lock(page));
        PageEntry& entry = mem_.entry(page);
        if (entry.state == SM_P) {
            // Perdimos la copia S mientras esperábamos el upgrade (sección 3.5): el home contestará la
            // petición pendiente con PAGE_DATA(M) en vez de UPGRADE_ACK.
            entry.state = IM_P;
        } else if (entry.state == S) {
            mem_.apply_prot(page, I);
            entry.state = I;
        }
        // Cualquier otro estado: INVALIDATE atrasado o duplicado de una copia que ya no tenemos en S.
    }

    Header ack;
    ack.type = INVALIDATE_ACK;
    ack.page_id = page;
    ack.src_node = my_node_id_;
    data_net_.send(conn, ack, nullptr, 0);
}

// El home pide la página que tenemos en M (y quizá que la descartemos).
void Pager::on_fetch(const std::shared_ptr<Connection>& conn, const Header& h, bool invalidate) {
    page_id_t page = h.page_id;
    std::vector<uint8_t> data;
    version_t version = 0;
    bool have_data = false;

    {
        std::lock_guard<std::mutex> lk(mem_.page_lock(page));
        PageEntry& entry = mem_.entry(page);
        if (entry.state == M) {
            // Primero quitar el permiso de escritura y después copiar: al revés se podría perder una
            // escritura hecha entre ambos pasos. La vista de sistema sigue viendo los bytes.
            page_state_t next = invalidate ? I : S;
            mem_.apply_prot(page, next);
            data.resize(mem_.page_size());
            mem_.copy_out(page, data.data());
            entry.state = next;
            version = entry.version;
            have_data = true;
        }
        // No está en M: FETCH atrasado de una página que ya no es nuestra. El directorio del home ya
        // tiene (o tendrá) los datos de quien realmente recibió M.
    }

    if (!have_data) return;
    Header reply;
    reply.type = FETCH_REPLY;
    reply.page_id = page;
    reply.page_version = version;
    reply.src_node = my_node_id_;
    data_net_.send(conn, reply, data.data(), data.size());
}

void Pager::on_coherence_message(const std::shared_ptr<Connection>& conn, const Header& h, const uint8_t* payload) {
    switch (h.type) {
        case PAGE_DATA:
            on_page_data(h, payload);
            break;
        case UPGRADE_ACK:
            on_upgrade_ack(h);
            break;
        case INVALIDATE:
            on_invalidate(conn, h);
            break;
        case FETCH:
            on_fetch(conn, h, false);
            break;
        case FETCH_INVALIDATE:
            on_fetch(conn, h, true);
            break;
        default:
            // PAGE_REQUEST, FETCH_REPLY, INVALIDATE_ACK: asuntos del home (directory.cpp), no de este
            // nodo como solicitante o dueño de una copia.
            break;
    }
}

void Pager::on_error(const std::shared_ptr<Connection>&, const Header& h, const uint8_t*) {
    // Se identifica por page_id y no por seq: hay como máximo un PAGE_REQUEST en vuelo por página
    // (ver handle_fault). Por eso directory.cpp devuelve el page_id de la petición en el ERROR.
    page_id_t page = h.page_id;
    std::lock_guard<std::mutex> lk(mem_.page_lock(page));
    PageEntry& entry = mem_.entry(page);
    if (!is_transitional(entry.state)) return;  // nada nuestro espera esta página

    entry.state = I;  // la petición falló; la página sigue tan inaccesible como antes
    uint16_t w = entry.waiters_head;
    entry.waiters_head = NO_WAITER;
    while (w != NO_WAITER) {
        uint16_t next = faults_[w].next_waiter;
        resolve_slot(w, h.status);
        w = next;
    }
}
