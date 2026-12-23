// UsbPuente: pasa el trafico USB/IP entre QEMU y usbipd y vigila la recepcion del AX9U.
// rtw89_usb_read_port_complete() no vuelve a pedir datos si una lectura acaba con error, y
// tras 8 errores el adaptador se queda sordo. Aqui esas lecturas se entregan como vacias
// (estado 0, longitud 0), caso en el que el driver si repite la peticion.
//
// Un envio multiplo de 512 bytes necesita detras un paquete vacio que marque el final, pero
// el driver de usbipd (VBoxUSB) no lo manda (usbipd-win #924). El chip lo junta entonces con
// el siguiente, da un error de tamano (HOST_DISPATCHER_ERR 0x20) y se detiene: era el corte
// al cambiar de ventana. Pad() alarga esos paquetes 8 bytes para que no hagan falta.
//
// Tambien puede limitar cuantos envios tiene pendientes cada canal de salida. El driver de Linux
// 7.0 no lo hace (check_and_reclaim_tx_resource devuelve siempre 42) y las rafagas se
// acumulan. El segundo argumento es un archivo con dos numeros que se lee cada segundo:
// envios pendientes por canal y microsegundos de espera por cada kB enviado (0 = sin limite).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

struct Urb { uint32_t ep; bool in; };
struct Stats
{
    uint64_t done = 0, bytes = 0, last_done = 0;
    int pending = 0, most = 0;                 // enviados a usbipd sin respuesta
    int64_t next = 0;                          // cuando puede salir el siguiente
    size_t longest = 0;                        // cola mas larga
    std::deque<std::vector<uint8_t>> queue;    // esperando hueco
    std::map<int, uint64_t> errors;
};
static std::atomic_int g_limit{0}, g_pace{0};
static std::atomic_int g_waiting{0};           // envios en cola
static int64_t Micros()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static std::mutex g_to_usb, g_to_vm;           // orden: g_to_usb, g_lock, g_to_vm
static std::mutex g_lock;
static std::unordered_map<uint32_t, Urb> g_urbs;
static std::unordered_map<uint32_t, uint32_t> g_unlinks; // anulacion -> peticion
static std::map<uint32_t, Stats> g_stats; // extremo * 2 + entrada

static uint32_t Get(const uint8_t* p) { return ntohl(*reinterpret_cast<const uint32_t*>(p)); }
static bool Read(SOCKET s, uint8_t* p, size_t n)
{
    while (n)
    {
        const int got = recv(s, reinterpret_cast<char*>(p), int(n), 0);
        if (got <= 0) return false;
        p += got; n -= got;
    }
    return true;
}
static bool Write(SOCKET s, const uint8_t* p, size_t n)
{
    while (n)
    {
        const int sent = send(s, reinterpret_cast<const char*>(p), int(n), 0);
        if (sent <= 0) return false;
        p += sent; n -= sent;
    }
    return true;
}

static void Put(uint8_t* p, uint32_t v) { *reinterpret_cast<uint32_t*>(p) = htonl(v); }
static bool Room(const Stats& s) // con g_lock
{
    return (!g_limit || s.pending < g_limit) && (!g_pace || Micros() >= s.next);
}
static void Sent(Stats& s, uint32_t seq, Urb urb, size_t size) // con g_lock
{
    if (!urb.in) s.next = std::max(s.next, Micros()) + int64_t(size) * g_pace / 1024;
    if (!s.pending) s.last_done = GetTickCount64();
    g_urbs[seq] = urb;
    s.most = std::max(s.most, ++s.pending);
}
// Saca de las colas lo que ya cabe.
static bool Pump(SOCKET usb)
{
    std::lock_guard send_lock(g_to_usb);
    for (;;)
    {
        std::vector<uint8_t> next;
        {
            std::lock_guard lock(g_lock);
            for (auto& [key, s] : g_stats)
                if (!s.queue.empty() && Room(s))
                {
                    next = std::move(s.queue.front());
                    s.queue.pop_front();
                    --g_waiting;
                    Sent(s, Get(&next[4]), Urb{key / 2, false}, next.size() - 48);
                    break;
                }
        }
        if (next.empty()) return true;
        if (!Write(usb, next.data(), next.size())) return false;
    }
}

static std::atomic<uint64_t> g_padded{0}, g_unpadded{0};
// Alarga un paquete de datos en su descriptor (rtw89_txwd_body: 24 bytes, y 24 mas con
// WD_INFO_EN) y al final. Lo que sobra tras el paquete IP lo ignora quien lo recibe.
static bool g_rtw88 = false, g_pad = true;
// rtw88 (rtw_tx_desc) puede llevar varios paquetes seguidos, cada uno en un multiplo de 8 bytes.
// Solo se alarga el ultimo, y solo si toda la cadena cuadra. La suma de control es un XOR de
// palabras de 16 bits que incluye el tamano, asi que basta con aplicar el cambio.
static size_t PadRtw88(uint8_t* data, size_t size)
{
    for (size_t at = 0; at + 40 <= size;)
    {
        uint32_t w0, w1;
        uint16_t sum;
        memcpy(&w0, data + at, 4);
        memcpy(&w1, data + at + 4, 4);
        memcpy(&sum, data + at + 28, 2);
        const size_t head = w0 >> 16 & 0xFF, length = w0 & 0xFFFF, end = at + head + length;
        if ((head != 40 && head != 48) || !length || (w1 >> 8 & 31) > 7) break; // solo datos, no balizas ni ordenes
        if (end == size)
        {
            if (length + 8 > 0xFFFF) break;
            const uint16_t longer = uint16_t(length + 8);
            sum ^= uint16_t(length) ^ longer;
            memcpy(data + at, &longer, 2);
            memcpy(data + at + 28, &sum, 2);
            memset(data + size, 0, 8);
            ++g_padded;
            return size + 8;
        }
        at = (end + 7) & ~size_t(7);
    }
    ++g_unpadded;
    return size;
}
static size_t Pad(uint8_t* data, size_t size)
{
    if (!g_pad || !size || size % 512) return size;
    uint32_t word0, word2;
    memcpy(&word0, data, 4);
    memcpy(&word2, data + 8, 4);
    const size_t info = word0 & (1u << 22) ? 24 : 0, length = word2 & 0x3FFF;
    if (g_rtw88) return PadRtw88(data, size);
    if (length + info + 24 != size && length + info + 32 != size) // 32 en el 8852C (rtw89_txwd_body_v1)
    {
        if (++g_unpadded <= 20) printf("PUENTE multiplo de 512 sin arreglar: %zu bytes, palabras %08x %08x\n", size, word0, word2);
        return size;
    }
    word2 += 8;
    memcpy(data + 8, &word2, 4);
    memset(data + size, 0, 8);
    ++g_padded;
    return size + 8;
}

static void Requests(SOCKET from, SOCKET to)
{
    std::vector<uint8_t> b(64 + (1 << 20));
    while (Read(from, b.data(), 48))
    {
        size_t extra = 0;
        const uint32_t command = Get(&b[0]);
        if (command == 1)
        {
            const Urb urb{Get(&b[16]), Get(&b[12]) == 1};
            if (!urb.in) extra = Get(&b[24]);
            if (extra > (1 << 20) || (extra && !Read(from, &b[48], extra))) break;
            if (!urb.in && urb.ep)
            {
                const size_t padded = Pad(&b[48], extra);
                if (padded != extra) { extra = padded; Put(&b[24], uint32_t(extra)); }
            }
            std::lock_guard send_lock(g_to_usb);
            {
                std::lock_guard lock(g_lock);
                auto& s = g_stats[urb.ep * 2 + urb.in];
                if (!urb.in && urb.ep && (!s.queue.empty() || !Room(s)))
                {
                    s.queue.emplace_back(b.begin(), b.begin() + 48 + extra);
                    ++g_waiting;
                    s.longest = std::max(s.longest, s.queue.size());
                    continue;
                }
                Sent(s, Get(&b[4]), urb, extra);
            }
            if (!Write(to, b.data(), 48 + extra)) break;
        }
        else if (command == 2)
        {
            const uint32_t victim = Get(&b[20]);
            std::lock_guard send_lock(g_to_usb);
            bool queued = false;
            {
                std::lock_guard lock(g_lock);
                for (auto& [key, s] : g_stats)
                    for (auto it = s.queue.begin(); it != s.queue.end(); ++it)
                        if (Get(&(*it)[4]) == victim) { s.queue.erase(it); --g_waiting; queued = true; break; }
                if (!queued) g_unlinks[Get(&b[4])] = victim;
            }
            if (queued)
            {   // no habia salido de aqui: se contesta que ha quedado anulada (-ECONNRESET)
                uint8_t r[48]{};
                Put(&r[0], 4); memcpy(&r[4], &b[4], 4); Put(&r[20], uint32_t(-104));
                std::lock_guard vm_lock(g_to_vm);
                if (!Write(from, r, 48)) break;
            }
            else if (!Write(to, b.data(), 48)) break;
        }
        else { printf("PUENTE peticion desconocida %u\n", command); break; }
    }
    shutdown(from, SD_BOTH);
    shutdown(to, SD_BOTH);
}

static void Replies(SOCKET from, SOCKET to)
{
    std::vector<uint8_t> b(48 + (1 << 20));
    while (Read(from, b.data(), 48))
    {
        size_t extra = 0;
        const uint32_t command = Get(&b[0]), seq = Get(&b[4]);
        if (command == 3)
        {
            const int status = int(Get(&b[20]));
            const uint32_t length = Get(&b[24]);
            std::lock_guard lock(g_lock);
            const auto it = g_urbs.find(seq);
            if (it == g_urbs.end()) { printf("PUENTE respuesta sin peticion %u\n", seq); break; }
            const Urb urb = it->second;
            g_urbs.erase(it);
            if (urb.in) extra = length;
            auto& s = g_stats[urb.ep * 2 + urb.in];
            --s.pending; ++s.done; s.bytes += length; s.last_done = GetTickCount64();
            if (status)
            {
                if (++s.errors[status] <= 20)
                    printf("PUENTE error extremo=%u %s estado=%d longitud=%u\n", urb.ep, urb.in ? "entrada" : "salida", status, length);
                if (urb.in && urb.ep && extra == 0) memset(&b[20], 0, 4);
            }
        }
        else if (command == 4)
        {   // si se anulo a tiempo (estado distinto de 0) su respuesta ya no llegara
            std::lock_guard lock(g_lock);
            const auto unlink = g_unlinks.find(seq);
            if (unlink != g_unlinks.end())
            {
                const auto it = g_urbs.find(unlink->second);
                if (Get(&b[20]) && it != g_urbs.end())
                {
                    --g_stats[it->second.ep * 2 + it->second.in].pending;
                    g_urbs.erase(it);
                }
                g_unlinks.erase(unlink);
            }
        }
        else { printf("PUENTE respuesta desconocida %u\n", command); break; }
        if (extra > (1 << 20) || (extra && !Read(from, &b[48], extra))) break;
        {
            std::lock_guard vm_lock(g_to_vm);
            if (!Write(to, b.data(), 48 + extra)) break;
        }
        if (!Pump(from)) break;
    }
    shutdown(from, SD_BOTH);
    shutdown(to, SD_BOTH);
}

static SOCKET Connect(uint16_t port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{AF_INET, htons(port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a))) { closesocket(s); return INVALID_SOCKET; }
    return s;
}

// Comprueba el alargado con paquetes inventados, sin adaptador.
static int SelfTest()
{
    int bad = 0;
    const auto check = [&](const char* name, bool ok) { printf("  %-46s %s\n", name, ok ? "bien" : "MAL"); bad += !ok; };
    const auto put = [](std::vector<uint8_t>& b, size_t at, uint32_t v) { memcpy(&b[at], &v, 4); };
    const auto sum = [](const uint8_t* d) { uint16_t x = 0, w; for (int i = 0; i < 16; ++i) { memcpy(&w, d + i * 2, 2); if (i != 14) x ^= w; } return x; };
    const auto rtw88 = [&](std::vector<uint8_t>& b, size_t at, uint32_t head, uint32_t length, uint32_t queue) {
        b.resize(at + head + length + 0, 0xAB);
        put(b, at, length | head << 16 | 1u << 26);
        put(b, at + 4, queue << 8);
        const uint16_t s = sum(&b[at]);
        memcpy(&b[at + 28], &s, 2);
    };
    const auto pad = [](std::vector<uint8_t>& b) { const size_t n = b.size(); b.resize(n + 8, 0xCD); const size_t r = Pad(b.data(), n); b.resize(r); return r - n; };
    const auto valid = [&](std::vector<uint8_t>& b, size_t at) { uint16_t s; memcpy(&s, &b[at + 28], 2); return s == sum(&b[at]); };
    for (uint32_t body : {24u, 32u})
    {
        g_rtw88 = false;
        std::vector<uint8_t> b(1024);
        put(b, 0, 1u << 22);
        put(b, 8, 1024 - body - 24);
        const bool grown = pad(b) == 8;
        uint32_t length;
        memcpy(&length, &b[8], 4);
        check(body == 24 ? "rtw89, como el AX9U" : "rtw89, 8852C", grown && length == 1024 - body - 24 + 8 && b.size() == 1032);
    }
    g_rtw88 = true;
    std::vector<uint8_t> one;
    rtw88(one, 0, 40, 512 - 40, 0);
    check("rtw88, un paquete", pad(one) == 8 && valid(one, 0) && one[0] + one[1] * 256 == 480);
    std::vector<uint8_t> many;
    rtw88(many, 0, 48, 301, 5);
    many.resize((many.size() + 7) & ~size_t(7));
    const size_t second = many.size();
    rtw88(many, second, 48, uint32_t(1024 - second - 48), 5);
    const auto first = std::vector<uint8_t>(many.begin(), many.begin() + second);
    check("rtw88, varios juntos: solo cambia el ultimo", pad(many) == 8 && valid(many, second) && std::equal(first.begin(), first.end(), many.begin()));
    std::vector<uint8_t> beacon;
    rtw88(beacon, 0, 48, 512 - 48, 16);
    check("rtw88, una baliza no se toca", pad(beacon) == 0);
    std::vector<uint8_t> noise(1024, 0x5A);
    check("algo desconocido no se toca", pad(noise) == 0);
    std::vector<uint8_t> normal;
    rtw88(normal, 0, 48, 600, 0);
    check("los demas tamanos no se tocan", pad(normal) == 0);
    g_pad = false;
    std::vector<uint8_t> other;
    rtw88(other, 0, 48, 512 - 48, 0);
    check("otras marcas no se tocan", pad(other) == 0);
    printf("fallos: %d\n", bad);
    return bad;
}

int main(int argc, char** argv)
{
    if (argc == 2 && !strcmp(argv[1], "--prueba")) return SelfTest();
    if (argc != 3 && argc != 4) return 2;
    if (argc == 4) { g_rtw88 = !strncmp(argv[3], "rtw88", 5); g_pad = g_rtw88 || !strncmp(argv[3], "rtw89", 5); }
    static const char* const limit_file = argv[2];
    setvbuf(stdout, nullptr, _IONBF, 0);
    timeBeginPeriod(1);
    PROCESS_POWER_THROTTLING_STATE power{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power, sizeof(power));
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{AF_INET, htons(uint16_t(atoi(argv[1])))};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a)) || listen(listener, 1)) { puts("PUENTE no puede escuchar"); return 1; }
    puts("PUENTE listo");
    // Termina solo si desaparece el programa que lo abrio.
    std::thread([] { char c; while (fread(&c, 1, 1, stdin) == 1) {} ExitProcess(0); }).detach();
    std::thread([] {
        bool stuck = false;
        for (int second = 0;; ++second)
        {
            int limit = 0, pace = 0;
            if (FILE* f = fopen(limit_file, "r")) { if (fscanf(f, "%d %d", &limit, &pace) < 1) limit = pace = 0; fclose(f); }
            if (limit != g_limit || pace != g_pace) { g_limit = limit; g_pace = pace; printf("PUENTE limite=%d ritmo=%d us/kB\n", limit, pace); }
            Sleep(1000);
            {   // atasco: un canal de salida sin ninguna respuesta durante 3 segundos
                std::lock_guard lock(g_lock);
                for (auto& [key, s] : g_stats)
                    if (!stuck && !(key & 1) && key > 1 && s.pending > 0 && GetTickCount64() - s.last_done > 3000)
                    {
                        stuck = true;
                        printf("ATASCO canal=%u pendientes=%d cola=%zu\n", key / 2, s.pending, s.queue.size());
                    }
            }
            if (second % 5 != 4) continue;
            SYSTEMTIME t;
            GetLocalTime(&t);
            std::lock_guard lock(g_lock);
            if (g_stats.empty()) continue;
            printf("USB %02d:%02d:%02d", t.wHour, t.wMinute, t.wSecond);
            for (auto& [key, s] : g_stats)
            {
                uint64_t errors = 0;
                for (auto& [status, n] : s.errors) errors += n;
                printf(" | %u%s hechas=%llu pend=%d kB=%llu err=%llu max=%d cola=%zu", key / 2, key & 1 ? "E" : "S", s.done, s.pending, s.bytes / 1024, errors, s.most, s.longest);
                s.most = 0; s.longest = 0;
            }
            printf(" | arreglados=%llu\n", g_padded.load());
        }
    }).detach();
    SOCKET vm = accept(listener, nullptr, nullptr), usb = Connect(3240);
    if (vm == INVALID_SOCKET || usb == INVALID_SOCKET) { puts("PUENTE sin conexion"); return 1; }
    const int on = 1;
    setsockopt(vm, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
    setsockopt(usb, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
    // Primero la peticion de importar el aparato; despues solo mensajes de 48 bytes mas datos.
    std::vector<uint8_t> b(320);
    if (!Read(vm, b.data(), 40) || !Write(usb, b.data(), 40) || !Read(usb, b.data(), 8)) return 1;
    const bool ok = Get(&b[4]) == 0;
    if ((ok && !Read(usb, &b[8], 312)) || !Write(vm, b.data(), ok ? 320 : 8) || !ok) { puts("PUENTE: usbipd rechaza el aparato"); return 1; }
    std::thread([usb] { // suelta lo que espera turno
        while (true)
            if (!g_waiting) Sleep(1);
            else if (!Pump(usb)) return;
            else for (const int64_t until = Micros() + 50; Micros() < until;) YieldProcessor();
    }).detach();
    std::thread requests(Requests, vm, usb);
    Replies(usb, vm);
    requests.join();
    puts("PUENTE cerrado");
    return 0;
}
