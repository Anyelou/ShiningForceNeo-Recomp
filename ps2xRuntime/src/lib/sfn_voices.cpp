// SFN (19-12): doblaje japones. Ver include/sfn_voices.h.

#include "sfn_voices.h"
#include "sfn_gamedata.h"
#include "sfn_options.h"
#include "sfn_diag.h" // kSfnDiag: trazas solo en la version de desarrollo

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace
{
    constexpr uint32_t kSector = 2048u;
    constexpr uint32_t kHuecos = 64u, kSectoresHueco = 256u; // ventana: 64 voces de hasta 512 KB (la mayor, 310 KB)
    constexpr uint32_t kMuda = 1u;

    struct Voz
    {
        uint32_t sector, bytes, marcas;
    };
    struct Banco
    {
        uint32_t entrada, pos, bytesUsa, bytesJp, posPaquete, fnvUsa;
        uint32_t posFicha, bytesFicha; // ficha del banco en la entrada anterior (indice): la inglesa y despues la japonesa
    };
    struct Paquete
    {
        std::unordered_map<uint32_t, Voz> voces;
        std::vector<Banco> bancos;
        SfnVocesInfo info;
    };
    struct Hueco
    {
        std::vector<uint8_t> datos;
        uint32_t entrada = 0;
    };

    std::mutex g_mtx;
    Paquete g_paq;
    std::filesystem::file_time_type g_paqFecha{};
    std::chrono::steady_clock::time_point g_mirado{};

    std::array<Hueco, kHuecos> g_huecos;
    uint32_t g_siguiente = 0;
    std::vector<std::pair<uint32_t, uint32_t>> g_afs; // SFBGM.AFS: desplazamiento y tamano
    uint32_t g_ventana = 0;                           // primer sector de la ventana dentro del AFS (0: sin ventana)

    std::filesystem::path g_dirimage;  // DIRIMAGE.DAT que usa el juego (ingles o espanol)
    uint64_t g_entSector = 0;          // entrada cambiada que se esta cargando
    std::vector<uint8_t> g_entDatos;
    // Cada entrada de datos N va con su indice N-1 (posiciones dentro de N y que grito va con cada accion): si el indice
    // se cargo en japones, los datos tambien, aunque se cambie la opcion o se borre el paquete entre medias; y al reves.
    // Por eso los bancos se leen y comprueban al cargar el indice. Lista vacia: pareja en ingles.
    struct BancoListo
    {
        Banco b;
        std::vector<uint8_t> datos;
    };
    std::unordered_map<uint32_t, std::vector<BancoListo>> g_pareja;

    uint32_t fnv(const uint8_t *d, size_t n)
    {
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < n; ++i)
            h = (h ^ d[i]) * 16777619u;
        return h;
    }

    bool leerTrozo(const std::filesystem::path &ruta, uint64_t pos, uint8_t *dst, size_t n)
    {
        FILE *f = _wfopen(ruta.c_str(), L"rb");
        if (!f)
            return false;
        const bool ok = _fseeki64(f, static_cast<long long>(pos), SEEK_SET) == 0 && std::fread(dst, 1, n, f) == n;
        std::fclose(f);
        return ok;
    }

    // Lee voices_jp\voices.idx si ha cambiado (se puede crear o rehacer con el juego abierto). Con g_mtx cogido.
    void mirarPaquete(bool ya)
    {
        const auto ahora = std::chrono::steady_clock::now();
        if (!ya && g_mirado != std::chrono::steady_clock::time_point{} && ahora - g_mirado < std::chrono::seconds(1))
            return;
        g_mirado = ahora;
        std::error_code ec;
        const std::filesystem::path idx = L"voices_jp/voices.idx", bin = L"voices_jp/voices.bin", ban = L"voices_jp/banks.bin";
        const auto fecha = std::filesystem::last_write_time(idx, ec);
        if (ec)
        {
            g_paq = Paquete{};
            g_paqFecha = {};
            return;
        }
        if (fecha == g_paqFecha)
        {
            // El indice sigue igual, pero han podido borrar las voces.
            if (g_paq.info.instaladas && !std::filesystem::exists(bin, ec))
                g_paq = Paquete{};
            return;
        }
        g_paqFecha = fecha;
        g_paq = Paquete{};
        const uint64_t tam = std::filesystem::file_size(idx, ec), tamBin = ec ? 0 : std::filesystem::file_size(bin, ec);
        if (ec || tam < 24 || tam > (4u << 20))
        {
            std::fprintf(stderr, "[sfn:voces] voices_jp incompleto: se usan las voces inglesas\n");
            return;
        }
        std::vector<uint8_t> d(static_cast<size_t>(tam));
        uint32_t cab[4] = {};
        if (!leerTrozo(idx, 0, d.data(), d.size()) || std::memcmp(d.data(), "SFNVOICE", 8) != 0 || (std::memcpy(cab, d.data() + 8, 16), cab[0] != 2u) ||
            static_cast<uint64_t>(cab[1]) * 16u + static_cast<uint64_t>(cab[2]) * sizeof(Banco) + 24u != tam)
        {
            std::fprintf(stderr, "[sfn:voces] voices_jp\\voices.idx no es valido: se usan las voces inglesas\n");
            return;
        }
        Paquete p;
        const uint8_t *q = d.data() + 24;
        int fuera = 0;
        for (uint32_t i = 0; i < cab[1]; ++i, q += 16)
        {
            uint32_t v[4];
            std::memcpy(v, q, 16);
            if (!(v[3] & kMuda) && (v[2] == 0 || static_cast<uint64_t>(v[1]) * kSector + v[2] > tamBin))
            {
                ++fuera; // paquete cortado: esa voz se queda en ingles
                continue;
            }
            p.voces[v[0]] = Voz{v[1], v[2], v[3]};
            ++((v[3] & kMuda) ? p.info.mudas : p.info.voces);
        }
        const uint64_t tamBan = std::filesystem::file_size(ban, ec);
        std::vector<uint32_t> malas; // entradas con algun banco que no esta: se quedan enteras en ingles
        for (uint32_t i = 0; i < cab[2]; ++i, q += sizeof(Banco))
        {
            Banco b;
            std::memcpy(&b, q, sizeof b);
            if (!ec && static_cast<uint64_t>(b.posPaquete) + b.bytesJp <= tamBan && b.bytesJp <= (4u << 20) && b.bytesUsa <= (4u << 20) &&
                b.bytesFicha >= 16u && b.bytesFicha <= 16384u && static_cast<uint64_t>(b.posFicha) + 2u * b.bytesFicha <= tamBan)
                p.bancos.push_back(b);
            else
                malas.push_back(b.entrada);
        }
        std::erase_if(p.bancos, [&](const Banco &b) { return std::find(malas.begin(), malas.end(), b.entrada) != malas.end(); });
        std::sort(p.bancos.begin(), p.bancos.end(), [](const Banco &a, const Banco &b) { return a.entrada != b.entrada ? a.entrada < b.entrada : a.pos < b.pos; });
        for (int i = 0; i < 26; ++i)
        {
            wchar_t n[40];
            std::swprintf(n, 40, L"voices_jp/video_%02d.adx", i);
            if (std::filesystem::exists(n, ec))
                ++p.info.videos;
        }
        p.info.instaladas = p.info.voces > 0;
        std::fprintf(stderr, "[sfn:voces] voices_jp: %d voces, %d mudas, %zu bancos, %d videos%s\n", p.info.voces, p.info.mudas, p.bancos.size(),
                     p.info.videos, fuera ? " (faltan datos: el resto en ingles)" : "");
        g_paq = std::move(p);
    }

    bool g_alterna = false; // prueba (sfn_voces_alterna.txt): el doblaje cambia en cada frase y en cada carga
    void alternar()
    {
        static const bool prueba = !sfnModoRelease() && std::filesystem::exists("sfn_voces_alterna.txt");
        if (prueba)
            g_alterna = !g_alterna;
    }

    bool japonesas(bool ya)
    {
        if ((sfnOpciones().doblaje == 1) == g_alterna)
            return false;
        mirarPaquete(ya);
        return g_paq.info.instaladas;
    }

    std::filesystem::path rutaAfs() { return std::filesystem::path(sfnCarpetaJuego(0)) / L"SFBGM.AFS"; }

    // Indice del AFS ingles y ventana de sectores al final del video mas grande.
    bool prepararAfs()
    {
        if (!g_afs.empty())
            return g_ventana != 0;
        uint32_t cab[2] = {};
        if (!leerTrozo(rutaAfs(), 0, reinterpret_cast<uint8_t *>(cab), 8) || cab[0] != 0x00534641u || cab[1] < 100u || cab[1] > 20000u)
            return false;
        std::vector<std::pair<uint32_t, uint32_t>> t(cab[1]);
        static_assert(sizeof(std::pair<uint32_t, uint32_t>) == 8);
        if (!leerTrozo(rutaAfs(), 8, reinterpret_cast<uint8_t *>(t.data()), t.size() * 8u))
            return false;
        g_afs = std::move(t);
        size_t mayor = 0;
        for (size_t i = 1; i < 26 && i < g_afs.size(); ++i)
            if (g_afs[i].second > g_afs[mayor].second)
                mayor = i;
        if (g_afs[mayor].second / kSector >= 2u * kHuecos * kSectoresHueco)
            g_ventana = (g_afs[mayor].first + g_afs[mayor].second) / kSector - kHuecos * kSectoresHueco;
        std::fprintf(stderr, "[sfn:voces] ventana en el video %zu, sector 0x%x\n", mayor, g_ventana);
        return g_ventana != 0;
    }

    // ADX ingles con las muestras a cero: misma duracion, sin sonido.
    void callar(std::vector<uint8_t> &d)
    {
        if (d.size() < 32u || d[0] != 0x80)
            return;
        const size_t ini = ((static_cast<size_t>(d[2]) << 8) | d[3]) + 4u;
        const uint32_t bloque = d[5], canales = d[7];
        const uint32_t muestras = (static_cast<uint32_t>(d[12]) << 24) | (d[13] << 16) | (d[14] << 8) | d[15];
        const uint64_t n = static_cast<uint64_t>((muestras + 31u) / 32u) * bloque * canales;
        if (ini < d.size())
            std::memset(d.data() + ini, 0, static_cast<size_t>(std::min<uint64_t>(n, d.size() - ini)));
    }

    bool esFichero(const std::filesystem::path &p, const wchar_t *nombre)
    {
        const std::wstring n = p.filename().wstring();
        return _wcsicmp(n.c_str(), nombre) == 0;
    }
}

SfnVocesInfo sfnVocesInfo(bool ya)
{
    std::lock_guard<std::mutex> l(g_mtx);
    mirarPaquete(ya);
    return g_paq.info;
}

bool sfnVocesJaponesas()
{
    std::lock_guard<std::mutex> l(g_mtx);
    return japonesas(false);
}

bool sfnVocesVoz(uint32_t entrada, uint32_t &sector, uint32_t &sectores)
{
    std::lock_guard<std::mutex> l(g_mtx);
    alternar();
    if (!japonesas(true))
        return false;
    const auto it = g_paq.voces.find(entrada);
    if (it == g_paq.voces.end() || !prepararAfs() || entrada >= g_afs.size())
        return false;
    const Voz v = it->second;
    const bool muda = (v.marcas & kMuda) != 0;
    const uint32_t bytes = muda ? g_afs[entrada].second : v.bytes;
    if (bytes == 0 || bytes > kSectoresHueco * kSector)
        return false;
    std::vector<uint8_t> d(bytes);
    if (muda ? !leerTrozo(rutaAfs(), g_afs[entrada].first, d.data(), bytes)
             : !leerTrozo(L"voices_jp/voices.bin", static_cast<uint64_t>(v.sector) * kSector, d.data(), bytes))
        return false;
    if (muda)
        callar(d);
    else if (bytes < 40u || d[0] != 0x80 || d[1] != 0)
        return false; // el fichero no es el del indice: voz inglesa
    const auto be = [&d](size_t k) { return (uint32_t(d[k]) << 24) | (d[k + 1] << 16) | (d[k + 2] << 8) | d[k + 3]; };
    const double segundos = d.size() >= 16u && be(8) ? double(be(12)) / be(8) : 0.0; // para el registro
    const uint32_t h = g_siguiente++ % kHuecos;
    g_huecos[h].datos = std::move(d);
    g_huecos[h].entrada = entrada;
    sector = g_ventana + h * kSectoresHueco;
    sectores = (bytes + kSector - 1u) / kSector;
    static int n = 0;
    if (kSfnDiag && n++ < 3000)
        std::fprintf(stderr, "[sfn:voces] voz %u: %s, %.2f s, %u sectores (inglesa %u)\n", entrada, muda ? "muda" : "japonesa", segundos, sectores,
                     (g_afs[entrada].second + kSector - 1u) / kSector);
    return true;
}

uint32_t sfnVocesTamReserva(uint32_t entrada, uint32_t tam)
{
    std::lock_guard<std::mutex> l(g_mtx);
    int64_t r = tam;
    if (const auto it = g_pareja.find(entrada); it != g_pareja.end() && !it->second.empty())
    {
        for (const BancoListo &b : it->second)
            r += static_cast<int64_t>(b.b.bytesJp) - b.b.bytesUsa;
    }
    else if (japonesas(false))
    {
        for (const Banco &b : g_paq.bancos)
            if (b.entrada == entrada)
                r += static_cast<int64_t>(b.bytesJp) - b.bytesUsa;
    }
    return static_cast<uint32_t>(std::max<int64_t>(r, tam));
}

namespace
{
    // Lee los bancos japoneses de una entrada y comprueba que los que hay en el juego son los que se compararon al crear
    // el paquete. Su sitio se mira en DIRINFO.BIN, al lado de DIRIMAGE.DAT. Vacio si alguno no encaja.
    std::vector<BancoListo> prepararBancos(const std::vector<const Banco *> &bs)
    {
        uint32_t e[4];
        if (bs.empty() || !leerTrozo(g_dirimage.parent_path() / L"DIRINFO.BIN", 0x20u + 16ull * bs[0]->entrada, reinterpret_cast<uint8_t *>(e), 16))
            return {};
        std::vector<BancoListo> r;
        uint64_t fin = 0;
        for (const Banco *b : bs)
        {
            std::vector<uint8_t> u(b->bytesUsa), j(b->bytesJp);
            if (b->pos < fin || static_cast<uint64_t>(b->pos) + b->bytesUsa > e[3] || !leerTrozo(g_dirimage, static_cast<uint64_t>(e[2]) + b->pos, u.data(), u.size()) ||
                fnv(u.data(), u.size()) != b->fnvUsa)
                return {};
            if (!leerTrozo(L"voices_jp/banks.bin", b->posPaquete, j.data(), j.size()) || j.size() < 16u || std::memcmp(j.data(), "ps2_DTPK", 8) != 0)
                return {};
            fin = static_cast<uint64_t>(b->pos) + b->bytesUsa;
            r.push_back({*b, std::move(j)});
        }
        return r;
    }

    // Datos de la entrada con los bancos japoneses en su sitio.
    std::vector<uint8_t> componerDatos(const std::vector<BancoListo> &bs, const std::vector<uint8_t> &o)
    {
        std::vector<uint8_t> r;
        size_t p = 0;
        for (const BancoListo &b : bs)
        {
            const size_t fin = static_cast<size_t>(b.b.pos) + b.b.bytesUsa;
            if (b.b.pos < p || fin > o.size())
                return {};
            r.insert(r.end(), o.begin() + static_cast<std::ptrdiff_t>(p), o.begin() + b.b.pos);
            r.insert(r.end(), b.datos.begin(), b.datos.end());
            p = fin;
        }
        r.insert(r.end(), o.begin() + static_cast<std::ptrdiff_t>(p), o.end());
        return r;
    }

    // Indice (entrada anterior a los datos): se cambian las fichas de los bancos y las posiciones de lo que va detras.
    bool componerIndice(const std::vector<const Banco *> &bs, std::vector<uint8_t> &d)
    {
        const auto u32 = [&d](size_t k) { uint32_t v; std::memcpy(&v, d.data() + k, 4); return v; };
        for (const Banco *b : bs)
        {
            std::vector<uint8_t> f(2u * static_cast<size_t>(b->bytesFicha));
            if (!leerTrozo(L"voices_jp/banks.bin", b->posFicha, f.data(), f.size()))
                return false;
            const auto mitad = f.begin() + b->bytesFicha;
            const auto it = std::search(d.begin(), d.end(), f.begin(), mitad);
            if (it == d.end() || std::search(it + 1, d.end(), f.begin(), mitad) != d.end())
                return false; // tiene que estar una sola vez
            std::copy(mitad, f.end(), it);
        }
        // Al final: "NlFe", cuantas, y {donde va la direccion, 1, posicion en los datos menos 16}.
        size_t k = d.size() & ~static_cast<size_t>(3);
        while (k >= 4 && std::memcmp(d.data() + k - 4, "NlFe", 4) != 0)
            k -= 4;
        if (k < 4 || k + 4 > d.size())
            return false;
        const uint32_t n = u32(k);
        k += 4;
        if (n == 0 || static_cast<uint64_t>(n) * 12u > d.size() - k)
            return false;
        // SFN (27-12): detras solo puede haber relleno. El indice 1688 en espanol (22-12) lleva 84 ceros: con el limite de 15 que
        // habia aqui se rechazaba, y los gritos del banco comun (Max) se quedaban en ingles.
        if (std::any_of(d.begin() + static_cast<std::ptrdiff_t>(k + n * 12u), d.end(), [](uint8_t c) { return c != 0; }))
            return false;
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t v = u32(k + i * 12u + 8u);
            uint32_t nuevo = v;
            for (const Banco *b : bs)
                if (v + 16u > b->pos)
                {
                    if (v + 16u < b->pos + b->bytesUsa)
                        return false; // algo apunta dentro del banco
                    nuevo += b->bytesJp - b->bytesUsa;
                }
            std::memcpy(d.data() + k + i * 12u + 8u, &nuevo, 4);
        }
        return true;
    }
}

uint32_t sfnVocesEntrada(uint32_t entrada, uint32_t despl, uint32_t tam)
{
    std::lock_guard<std::mutex> l(g_mtx);
    g_entDatos.clear();
    alternar();
    const bool jp = japonesas(false);
    std::vector<const Banco *> bs; // los de la entrada siguiente, si esta es su indice
    for (const Banco &b : g_paq.bancos)
        if (b.entrada == entrada + 1u)
            bs.push_back(&b);
    const auto it = g_pareja.find(entrada);
    const bool esDatos = it != g_pareja.end() && !it->second.empty();
    const bool esIndice = !esDatos && jp && !bs.empty();
    if (const auto sig = g_pareja.find(entrada + 1u); sig != g_pareja.end())
        sig->second.clear(); // se vuelve a decidir con este indice
    if (!(esDatos || esIndice) || g_dirimage.empty() || tam == 0 || tam > (16u << 20))
        return 0;
    std::vector<uint8_t> o(tam);
    if (leerTrozo(g_dirimage, despl, o.data(), tam))
    {
        if (esDatos)
            g_entDatos = componerDatos(it->second, o);
        else if (std::vector<BancoListo> listos = prepararBancos(bs); !listos.empty() && componerIndice(bs, o))
        {
            g_pareja[entrada + 1u] = std::move(listos);
            g_entDatos = std::move(o);
        }
    }
    if (g_entDatos.empty())
    {
        std::fprintf(stderr, "[sfn:voces] entrada %u: no encaja con el paquete, gritos en ingles\n", entrada);
        return 0;
    }
    g_entSector = despl / kSector;
    if (kSfnDiag)
        std::fprintf(stderr, "[sfn:voces] entrada %u: %s en japones, %u -> %zu bytes\n", entrada, esDatos ? "bancos" : "indice", tam, g_entDatos.size());
    return static_cast<uint32_t>(g_entDatos.size());
}

bool sfnVocesLeer(const std::filesystem::path &fichero, uint64_t sector, uint8_t *dst, size_t bytes)
{
    std::lock_guard<std::mutex> l(g_mtx);
    const std::vector<uint8_t> *d = nullptr;
    uint64_t pos = 0;
    if (g_ventana != 0 && sector >= g_ventana && sector < static_cast<uint64_t>(g_ventana) + kHuecos * kSectoresHueco && esFichero(fichero, L"SFBGM.AFS"))
    {
        const uint64_t s = sector - g_ventana;
        d = &g_huecos[static_cast<size_t>(s / kSectoresHueco)].datos;
        pos = (s % kSectoresHueco) * kSector;
        if (kSfnDiag && !d->empty() && pos < d->size() && pos + bytes >= d->size())
        {
            static int n = 0;
            if (n++ < 400)
                std::fprintf(stderr, "[sfn:voces] voz %u leida hasta el final\n", g_huecos[static_cast<size_t>(s / kSectoresHueco)].entrada);
        }
    }
    else if (kSfnDiag && g_afs.size() > 5487u && japonesas(false) && sector >= g_afs[26].first / kSector && sector < g_afs[5487].first / kSector && esFichero(fichero, L"SFBGM.AFS"))
    {
        // Con el doblaje japones no deberia leerse ninguna voz inglesa, salvo las que no estan en el paquete.
        const auto v = std::upper_bound(g_afs.begin() + 26, g_afs.begin() + 5487, sector, [](uint64_t x, const auto &e) { return x < e.first / kSector; });
        static int n = 0;
        static size_t ultima = 0;
        if (const size_t e = static_cast<size_t>(v - g_afs.begin()) - 1u; e != ultima && n++ < 200)
            std::fprintf(stderr, "[sfn:voces] voz inglesa %zu leida del disco\n", ultima = e);
    }
    else if (esFichero(fichero, L"DIRIMAGE.DAT"))
    {
        if (g_dirimage.empty())
            g_dirimage = fichero;
        if (!g_entDatos.empty() && sector >= g_entSector && (sector - g_entSector) * kSector < g_entDatos.size())
        {
            d = &g_entDatos;
            pos = (sector - g_entSector) * kSector;
        }
    }
    else if (g_dirimage.empty() && esFichero(fichero, L"DIRINFO.BIN"))
        g_dirimage = fichero.parent_path() / L"DIRIMAGE.DAT"; // lo lee antes de cargar la primera entrada
    if (!d || d->empty())
        return false;
    const size_t n = pos < d->size() ? std::min<size_t>(bytes, d->size() - static_cast<size_t>(pos)) : 0;
    std::memcpy(dst, d->data() + pos, n);
    std::memset(dst + n, 0, bytes - n);
    return true;
}

std::string sfnVocesVideo(int id)
{
    std::lock_guard<std::mutex> l(g_mtx);
    if (!japonesas(true))
        return {};
    char n[48];
    std::snprintf(n, sizeof n, "voices_jp/video_%02d.adx", id);
    std::error_code ec;
    return std::filesystem::exists(n, ec) ? std::string(n) : std::string();
}
