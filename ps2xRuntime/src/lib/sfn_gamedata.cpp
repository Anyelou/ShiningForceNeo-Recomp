// SFN (17-11): version para publicar. Modo release, lector de imagenes ISO 9660 propio, comprobacion de la ISO de
// Shining Force Neo (USA, SLUS-21206), copia de sus ficheros a game\ y parche de la traduccion (game_es\).
// Ver include/sfn_gamedata.h. Este fichero usa windows.h: no incluye raylib (choca con sus nombres).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <objbase.h>
#include <shobjidl.h> // SFN (19-12): dialogo para elegir la copia japonesa (fichero o carpeta)
#include <fcntl.h>
#include <io.h>
#include <dxgi.h> // SFN (23-11): tarjeta grafica para el perfil de la primera vez

#include "sfn_gamedata.h"
#include "sfn_update.h"
#include "sfn_voices.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{
    // ------------------------------------------------------------------------------------------ utilidades
    std::wstring ancho(const std::string &s)
    {
        if (s.empty())
            return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }

    std::string estrecho(const std::wstring &w)
    {
        if (w.empty())
            return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }

    std::wstring exeRuta()
    {
        std::vector<wchar_t> b(32768);
        const DWORD n = GetModuleFileNameW(nullptr, b.data(), static_cast<DWORD>(b.size()));
        return std::wstring(b.data(), n);
    }

    constexpr uint64_t kFnv0 = 14695981039346656037ull;
    inline uint64_t fnv(const uint8_t *d, size_t n, uint64_t h = kFnv0)
    {
        for (size_t i = 0; i < n; ++i)
        {
            h ^= d[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    bool existeW(const wchar_t *f)
    {
        const DWORD a = GetFileAttributesW(f);
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    int64_t tamanoW(const wchar_t *f)
    {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        if (!GetFileAttributesExW(f, GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            return -1;
        return (static_cast<int64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
    }

    bool leerTodo(const wchar_t *f, std::vector<uint8_t> &out)
    {
        out.clear();
        FILE *h = _wfopen(f, L"rb");
        if (!h)
            return false;
        _fseeki64(h, 0, SEEK_END);
        const int64_t n = _ftelli64(h);
        _fseeki64(h, 0, SEEK_SET);
        out.resize(static_cast<size_t>(std::max<int64_t>(n, 0)));
        const bool ok = n >= 0 && std::fread(out.data(), 1, out.size(), h) == out.size();
        std::fclose(h);
        return ok;
    }

    // ------------------------------------------------------------------------------------------ datos esperados
    // Ficheros de la raiz del disco de Shining Force Neo (USA, SLUS-21206) con su tamano. Huellas FNV-1a de 64 bits del
    // ejecutable (el codigo recompilado del port sale de el: tiene que ser exactamente ese) y del indice DIRINFO.BIN
    // (el parche de la traduccion se hizo sobre el). Sacadas de la copia del usuario el 17-11.
    struct FicheroEsperado
    {
        const char *nombre;
        int64_t tam;
    };
    const FicheroEsperado kFicheros[] = {
        {"SYSTEM.CNF", 57}, {"SLUS_212.06", 3650716}, {"IOPRP300.IMG", 275345}, {"MODULES.BIN", 360592},
        {"DIRINFO.BIN", 27136}, {"DIRIMAGE.DAT", 708741120}, {"SFBGM.AFS", 1969311744}, {"0FLIST.DIR", 38},
    };
    constexpr uint64_t kFnvElf = 0xac46165fa6da38bdull;
    constexpr uint64_t kFnvDirinfo = 0xed3dc7138410e329ull;
    // SFN (23-11): nombres en ingles en la version publicada (antes datos_juego.ini, traduccion_es.sfnparche, juego\,
    // juego_es\, partidas\; sfnMigrarNombres renombra los de una instalacion anterior).
    const wchar_t *kMarca = L"game_data.ini";
    const wchar_t *kParche = L"translation_es.sfnpatch";
    std::wstring dirJ(int idioma) { return ancho(sfnCarpetaJuego(idioma)) + L"\\"; }

    // ------------------------------------------------------------------------------------------ lector ISO 9660
    // Imagen de 2048 bytes por sector (.iso) o de 2352 (.bin en modo 1 o modo 2 forma 1). Solo lee la raiz, que es donde
    // este disco tiene todos sus ficheros.
    struct FicheroIso
    {
        std::string nombre; // en mayusculas, sin ";1"
        uint32_t lba = 0;
        uint32_t tam = 0;
    };

    class Iso
    {
    public:
        ~Iso() { cerrar(); }
        void cerrar()
        {
            if (m_h != INVALID_HANDLE_VALUE)
                CloseHandle(m_h);
            m_h = INVALID_HANDLE_VALUE;
        }

        // 0 bien, 1 no se abre, 2 no es ISO 9660
        int abrir(const std::wstring &ruta)
        {
            cerrar();
            m_h = CreateFileW(ruta.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (m_h == INVALID_HANDLE_VALUE)
                return 1;
            const struct
            {
                uint32_t sector, cab;
            } formatos[] = {{2048, 0}, {2352, 24}, {2352, 16}};
            for (const auto &f : formatos)
            {
                m_sector = f.sector;
                m_cab = f.cab;
                uint8_t pvd[2048];
                if (leer(16, 0, 2048, pvd) && pvd[0] == 1 && std::memcmp(pvd + 1, "CD001", 5) == 0)
                {
                    m_raizLba = leU32(pvd + 156 + 2);
                    m_raizTam = leU32(pvd + 156 + 10);
                    return 0;
                }
            }
            return 2;
        }

        bool raiz(std::vector<FicheroIso> &out)
        {
            out.clear();
            if (m_raizTam == 0 || m_raizTam > (1u << 20))
                return false;
            std::vector<uint8_t> d(m_raizTam);
            if (!leer(m_raizLba, 0, m_raizTam, d.data()))
                return false;
            size_t p = 0;
            while (p < d.size())
            {
                const uint8_t len = d[p];
                if (len == 0) // el resto del sector va vacio
                {
                    p = (p / 2048 + 1) * 2048;
                    continue;
                }
                if (p + 33 > d.size() || p + len > d.size())
                    break;
                const uint8_t flags = d[p + 25], nl = d[p + 32];
                if (!(flags & 2) && nl > 0 && p + 33 + nl <= d.size())
                {
                    std::string n(reinterpret_cast<const char *>(&d[p + 33]), nl);
                    const size_t pc = n.find(';');
                    if (pc != std::string::npos)
                        n.resize(pc);
                    for (char &c : n)
                        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    out.push_back(FicheroIso{n, leU32(&d[p + 2]), leU32(&d[p + 10])});
                }
                p += len;
            }
            return true;
        }

        // n bytes desde el byte 'desde' del fichero que empieza en el sector lba.
        bool leer(uint64_t lba, uint64_t desde, size_t n, uint8_t *dst)
        {
            if (m_sector == 2048)
            {
                LARGE_INTEGER pos;
                pos.QuadPart = static_cast<LONGLONG>(lba * 2048u + desde);
                if (!SetFilePointerEx(m_h, pos, nullptr, FILE_BEGIN))
                    return false;
                while (n > 0)
                {
                    DWORD leido = 0;
                    const DWORD pedir = static_cast<DWORD>(std::min<size_t>(n, 1u << 26));
                    if (!ReadFile(m_h, dst, pedir, &leido, nullptr) || leido == 0)
                        return false;
                    dst += leido;
                    n -= leido;
                }
                return true;
            }
            // Sectores en bruto: se leen de 256 en 256 y se toman los 2048 bytes de datos de cada uno.
            std::vector<uint8_t> buf(256u * m_sector);
            uint64_t sec = lba + desde / 2048u;
            size_t dentro = static_cast<size_t>(desde % 2048u);
            while (n > 0)
            {
                const size_t sectores = std::min<size_t>(256u, (dentro + n + 2047u) / 2048u);
                LARGE_INTEGER pos;
                pos.QuadPart = static_cast<LONGLONG>(sec * m_sector);
                DWORD leido = 0;
                if (!SetFilePointerEx(m_h, pos, nullptr, FILE_BEGIN) ||
                    !ReadFile(m_h, buf.data(), static_cast<DWORD>(sectores * m_sector), &leido, nullptr) || leido < sectores * m_sector)
                    return false;
                for (size_t s = 0; s < sectores && n > 0; ++s)
                {
                    const size_t k = std::min<size_t>(n, 2048u - dentro);
                    std::memcpy(dst, &buf[s * m_sector + m_cab + dentro], k);
                    dst += k;
                    n -= k;
                    dentro = 0;
                }
                sec += sectores;
            }
            return true;
        }

    private:
        static uint32_t leU32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }
        HANDLE m_h = INVALID_HANDLE_VALUE;
        uint32_t m_sector = 2048, m_cab = 0, m_raizLba = 0, m_raizTam = 0;
    };

    const FicheroIso *buscar(const std::vector<FicheroIso> &fs, const char *n)
    {
        for (const FicheroIso &f : fs)
            if (f.nombre == n)
                return &f;
        return nullptr;
    }

    const char *T(bool ingles, const char *es, const char *en) { return ingles ? en : es; }

    // Comprobacion completa (con el resultado guardado por ruta: leer el ejecutable de la ISO tarda un momento).
    std::mutex g_compMtx;
    std::string g_compRuta, g_compRes;
    bool g_compIngles = false;

    std::string comprobar(const std::string &ruta, bool ingles, std::vector<FicheroIso> *ficheros)
    {
        Iso iso;
        const int a = iso.abrir(ancho(ruta));
        if (a == 1)
            return T(ingles, "No se puede abrir el fichero.", "The file cannot be opened.");
        if (a == 2)
            return T(ingles, "El fichero no es una imagen de disco ISO.", "The file is not an ISO disc image.");
        std::vector<FicheroIso> fs;
        if (!iso.raiz(fs))
            return T(ingles, "No se puede leer el contenido de la imagen.", "The contents of the image cannot be read.");
        const FicheroIso *cnf = buscar(fs, "SYSTEM.CNF");
        std::string textoCnf;
        if (cnf && cnf->tam < 4096)
        {
            textoCnf.resize(cnf->tam);
            if (!iso.leer(cnf->lba, 0, cnf->tam, reinterpret_cast<uint8_t *>(textoCnf.data())))
                textoCnf.clear();
        }
        if (textoCnf.find("BOOT2") == std::string::npos)
            return T(ingles, "No es un disco de PlayStation 2.", "It is not a PlayStation 2 disc.");
        if (textoCnf.find("SLUS_212.06") == std::string::npos)
        {
            std::string id;
            const size_t p = textoCnf.find("cdrom0:\\");
            if (p != std::string::npos)
                id = textoCnf.substr(p + 8, textoCnf.find_first_of(";\r\n", p + 8) - (p + 8));
            return std::string(T(ingles, "Es otro juego de PS2", "It is a different PS2 game")) + (id.empty() ? "" : " (" + id + ")") +
                   T(ingles, ". Hace falta Shining Force Neo de EE. UU. (SLUS-21206).", ". Shining Force Neo for the USA (SLUS-21206) is required.");
        }
        for (const FicheroEsperado &e : kFicheros)
        {
            const FicheroIso *f = buscar(fs, e.nombre);
            if (!f || static_cast<int64_t>(f->tam) != e.tam)
                return std::string(T(ingles, "La imagen está incompleta o es otra versión (", "The image is incomplete or a different version (")) + e.nombre + ").";
        }
        auto huella = [&](const char *n, uint64_t esperada)
        {
            const FicheroIso *f = buscar(fs, n);
            std::vector<uint8_t> d(f->tam);
            return iso.leer(f->lba, 0, d.size(), d.data()) && fnv(d.data(), d.size()) == esperada;
        };
        if (!huella("SLUS_212.06", kFnvElf) || !huella("DIRINFO.BIN", kFnvDirinfo))
            return T(ingles, "Es Shining Force Neo, pero no coincide con la versión SLUS-21206 (imagen modificada o dañada).",
                     "It is Shining Force Neo, but it does not match version SLUS-21206 (modified or damaged image).");
        if (ficheros)
            *ficheros = fs;
        return {};
    }

    // ------------------------------------------------------------------------------------------ marca de datos listos
    // game_data.ini: "english=1" cuando game\ esta completo y "spanish=<huella del parche>" cuando game_es\ se hizo
    // con ese parche. Se siguen leyendo las claves de antes del 23-11 ("ingles", "espanol").
    std::string leerMarca(const char *clave)
    {
        FILE *f = _wfopen(kMarca, L"r");
        if (!f)
            return {};
        const char *vieja = std::strcmp(clave, "english") == 0 ? "ingles" : "espanol";
        char linea[256];
        std::string res;
        while (std::fgets(linea, sizeof linea, f))
            for (const char *c : {vieja, clave})
            {
                const size_t lc = std::strlen(c);
                if (std::strncmp(linea, c, lc) == 0 && linea[lc] == '=')
                {
                    res = linea + lc + 1;
                    while (!res.empty() && (res.back() == '\n' || res.back() == '\r' || res.back() == ' '))
                        res.pop_back();
                }
            }
        std::fclose(f);
        return res;
    }

    void escribirMarca(const char *clave, const std::string &valor)
    {
        std::string ingles = leerMarca("english"), espanol = leerMarca("spanish");
        (std::strcmp(clave, "english") == 0 ? ingles : espanol) = valor;
        if (FILE *f = _wfopen(kMarca, L"w"))
        {
            std::fprintf(f, "; Game data prepared from the ISO. Delete this file to prepare it again.\n");
            if (!ingles.empty())
                std::fprintf(f, "english=%s\n", ingles.c_str());
            if (!espanol.empty())
                std::fprintf(f, "spanish=%s\n", espanol.c_str());
            std::fclose(f);
        }
    }

    std::string huellaParche()
    {
        std::vector<uint8_t> d;
        if (!leerTodo(kParche, d))
            return {};
        char t[32];
        std::snprintf(t, sizeof t, "%016llx", static_cast<unsigned long long>(fnv(d.data(), d.size())));
        return t;
    }

    bool inglesListo()
    {
        if (leerMarca("english") != "1")
            return false;
        for (const FicheroEsperado &e : kFicheros)
            if (tamanoW((dirJ(0) + ancho(e.nombre)).c_str()) != e.tam)
                return false;
        return true;
    }

    bool espanolListo()
    {
        const std::string h = leerMarca("spanish");
        for (const wchar_t *n : {L"DIRIMAGE.DAT", L"DIRINFO.BIN", L"SLUS_212.06", L"SFBGM.AFS"})
            if (!existeW((dirJ(1) + n).c_str()))
                return false;
        return !h.empty() && h == huellaParche();
    }

    // ------------------------------------------------------------------------------------------ preparacion
    struct Trabajo
    {
        std::mutex m;
        SfnPreparacion p;
        std::atomic<bool> cancelar{false};
        std::thread hilo;
    };
    Trabajo &trabajo()
    {
        static Trabajo t;
        return t;
    }

    void fase(const std::string &f, float progreso)
    {
        std::lock_guard<std::mutex> l(trabajo().m);
        trabajo().p.fase = f;
        trabajo().p.progreso = progreso;
    }
    void avance(float progreso)
    {
        std::lock_guard<std::mutex> l(trabajo().m);
        trabajo().p.progreso = progreso;
    }

    // Escritura con bufer grande, calculando la huella de lo escrito.
    class Escritor
    {
    public:
        explicit Escritor(const std::wstring &ruta)
        {
            m_h = CreateFileW(ruta.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            m_buf.reserve(8u << 20);
        }
        ~Escritor() { cerrar(); }
        bool ok() const { return m_h != INVALID_HANDLE_VALUE && m_ok; }
        void escribir(const uint8_t *d, size_t n)
        {
            m_fnv = fnv(d, n, m_fnv);
            m_total += n;
            while (n > 0)
            {
                const size_t k = std::min(n, m_buf.capacity() - m_buf.size());
                m_buf.insert(m_buf.end(), d, d + k);
                d += k;
                n -= k;
                if (m_buf.size() == m_buf.capacity())
                    vaciar();
            }
        }
        void ceros(size_t n)
        {
            static const uint8_t z[2048] = {};
            while (n > 0)
            {
                const size_t k = std::min<size_t>(n, sizeof z);
                escribir(z, k);
                n -= k;
            }
        }
        bool cerrar()
        {
            if (m_h == INVALID_HANDLE_VALUE)
                return m_ok;
            vaciar();
            CloseHandle(m_h);
            m_h = INVALID_HANDLE_VALUE;
            return m_ok;
        }
        uint64_t huella() const { return m_fnv; }
        uint64_t total() const { return m_total; }

    private:
        void vaciar()
        {
            size_t p = 0;
            while (m_ok && p < m_buf.size())
            {
                DWORD e = 0;
                if (!WriteFile(m_h, m_buf.data() + p, static_cast<DWORD>(m_buf.size() - p), &e, nullptr) || e == 0)
                    m_ok = false;
                p += e;
            }
            m_buf.clear();
        }
        HANDLE m_h = INVALID_HANDLE_VALUE;
        std::vector<uint8_t> m_buf;
        uint64_t m_fnv = kFnv0, m_total = 0;
        bool m_ok = true;
    };

    bool reemplazar(const std::wstring &parcial, const std::wstring &final_)
    {
        return MoveFileExW(parcial.c_str(), final_.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    }

    // Copia los ficheros de la raiz de la ISO a game\. Los que ya estan con su tamano se dejan (se copian siempre a
    // un .parcial y se renombran al terminar, asi que un fichero con su nombre final esta completo).
    std::string extraer(const std::string &ruta, bool ingles, uint64_t &hecho, uint64_t total)
    {
        std::vector<FicheroIso> fs;
        const std::string err = comprobar(ruta, ingles, &fs);
        if (!err.empty())
            return err;
        Iso iso;
        if (iso.abrir(ancho(ruta)) != 0)
            return T(ingles, "No se puede abrir la ISO.", "The ISO cannot be opened.");
        CreateDirectoryW(ancho(sfnCarpetaJuego(0)).c_str(), nullptr);
        std::vector<uint8_t> buf(16u << 20);
        for (const FicheroEsperado &e : kFicheros)
        {
            const FicheroIso *f = buscar(fs, e.nombre);
            const std::wstring destino = dirJ(0) + ancho(e.nombre), parcial = destino + L".partial";
            if (tamanoW(destino.c_str()) == e.tam)
            {
                hecho += f->tam;
                continue;
            }
            fase(std::string(T(ingles, "Copiando ", "Copying ")) + e.nombre + T(ingles, " de la ISO...", " from the ISO..."),
                 static_cast<float>(hecho) / static_cast<float>(total));
            Escritor w(parcial);
            if (!w.ok())
                return std::string(T(ingles, "No se puede escribir en la carpeta del juego (", "Cannot write to the game folder (")) + e.nombre + ").";
            uint64_t desde = 0;
            while (desde < f->tam)
            {
                if (trabajo().cancelar)
                    return T(ingles, "Cancelado.", "Cancelled.");
                const size_t k = static_cast<size_t>(std::min<uint64_t>(buf.size(), f->tam - desde));
                if (!iso.leer(f->lba, desde, k, buf.data()))
                    return std::string(T(ingles, "Error al leer la ISO (", "Error reading the ISO (")) + e.nombre + ").";
                w.escribir(buf.data(), k);
                if (!w.ok())
                    return T(ingles, "Error al escribir: ¿queda espacio en el disco?", "Write error: is there enough disk space?");
                desde += k;
                hecho += k;
                avance(static_cast<float>(hecho) / static_cast<float>(total));
            }
            if (!w.cerrar() || !reemplazar(parcial, destino))
                return T(ingles, "Error al escribir: ¿queda espacio en el disco?", "Write error: is there enough disk space?");
        }
        escribirMarca("english", "1");
        return {};
    }

    // Lector del parche (formato en herramientas_release\crear_parche.ps1).
    struct LectorParche
    {
        const std::vector<uint8_t> &d;
        size_t p = 0;
        bool mal = false;
        bool hay(size_t n) { return !mal && (mal = p + n > d.size(), !mal); }
        uint8_t u8() { return hay(1) ? d[p++] : 0; }
        uint32_t u32()
        {
            if (!hay(4))
                return 0;
            uint32_t v;
            std::memcpy(&v, &d[p], 4);
            p += 4;
            return v;
        }
        uint64_t u64()
        {
            if (!hay(8))
                return 0;
            uint64_t v;
            std::memcpy(&v, &d[p], 8);
            p += 8;
            return v;
        }
    };

    // Crea game_es\ a partir de game\ y del parche: DIRIMAGE.DAT reconstruido entrada a entrada (las cambiadas con las
    // operaciones del parche, alineadas a 2048 como las genero traduccion\herramientas\empaquetar.ps1), DIRINFO.BIN con
    // las posiciones nuevas, y el resto de ficheros como enlaces duros a los de game\ (o copias si no se puede).
    std::string parchear(bool ingles, uint64_t &hecho, uint64_t total)
    {
        const char *kMalParche = T(ingles, "El fichero de la traducción (translation_es.sfnpatch) falta o está dañado.",
                                   "The translation file (translation_es.sfnpatch) is missing or damaged.");
        std::vector<uint8_t> par;
        if (!leerTodo(kParche, par) || par.size() < 52 || std::memcmp(par.data(), "SFNPAR01", 8) != 0)
            return kMalParche;
        const std::string huellaPar = huellaParche();
        LectorParche lp{par};
        lp.p = 8;
        const uint32_t n = lp.u32();
        const uint64_t hInfoOrig = lp.u64(), hInfoNuevo = lp.u64(), tamImg = lp.u64(), hImg = lp.u64();
        const uint32_t nCambios = lp.u32();
        struct Cambio
        {
            uint32_t tamOrig, tamNuevo;
            uint64_t hOrig, hNuevo;
            size_t ops;
            uint32_t nOps;
        };
        std::vector<int> cambioDe(n, -1);
        std::vector<Cambio> cambios;
        for (uint32_t c = 0; c < nCambios && !lp.mal; ++c)
        {
            const uint32_t id = lp.u32();
            Cambio cb{};
            cb.tamOrig = lp.u32();
            cb.hOrig = lp.u64();
            cb.tamNuevo = lp.u32();
            cb.hNuevo = lp.u64();
            cb.nOps = lp.u32();
            cb.ops = lp.p;
            for (uint32_t o = 0; o < cb.nOps && !lp.mal; ++o)
            {
                if (lp.u8() == 0)
                    lp.p += 8;
                else
                    lp.p += lp.u32();
            }
            if (id >= n || lp.p > par.size())
                return kMalParche;
            cambioDe[id] = static_cast<int>(cambios.size());
            cambios.push_back(cb);
        }
        if (lp.mal)
            return kMalParche;

        std::vector<uint8_t> info;
        if (!leerTodo((dirJ(0) + L"DIRINFO.BIN").c_str(), info) || fnv(info.data(), info.size()) != hInfoOrig || info.size() < 0x20u + 16u * n)
            return T(ingles, "Los datos del juego no coinciden con la traducción: vuelve a elegir la ISO.",
                     "The game data does not match the translation: choose the ISO again.");
        FILE *src = _wfopen((dirJ(0) + L"DIRIMAGE.DAT").c_str(), L"rb");
        if (!src)
            return T(ingles, "No se puede leer game\\DIRIMAGE.DAT.", "Cannot read game\\DIRIMAGE.DAT.");
        CreateDirectoryW(ancho(sfnCarpetaJuego(1)).c_str(), nullptr);
        fase(T(ingles, "Aplicando la traducción al español...", "Applying the Spanish translation..."), static_cast<float>(hecho) / static_cast<float>(total));
        const std::wstring imgEs = dirJ(1) + L"DIRIMAGE.DAT", imgEsParcial = imgEs + L".partial", infoEs = dirJ(1) + L"DIRINFO.BIN";
        Escritor w(imgEsParcial);
        std::string error;
        std::vector<uint8_t> a, b, buf(4u << 20);
        uint64_t pos = 0;
        for (uint32_t i = 0; i < n && error.empty(); ++i)
        {
            if (trabajo().cancelar)
            {
                error = T(ingles, "Cancelado.", "Cancelled.");
                break;
            }
            const size_t e = 0x20u + 16u * i;
            uint32_t off, sz;
            std::memcpy(&off, &info[e + 8], 4);
            std::memcpy(&sz, &info[e + 12], 4);
            uint32_t tamNuevo = sz;
            _fseeki64(src, static_cast<long long>(off), SEEK_SET);
            if (cambioDe[i] < 0)
            {
                uint32_t queda = sz;
                while (queda > 0)
                {
                    const size_t k = std::min<size_t>(queda, buf.size());
                    if (std::fread(buf.data(), 1, k, src) != k)
                    {
                        error = T(ingles, "Error al leer game\\DIRIMAGE.DAT.", "Error reading game\\DIRIMAGE.DAT.");
                        break;
                    }
                    w.escribir(buf.data(), k);
                    queda -= static_cast<uint32_t>(k);
                }
            }
            else
            {
                const Cambio &cb = cambios[static_cast<size_t>(cambioDe[i])];
                a.resize(sz);
                if (sz != cb.tamOrig || std::fread(a.data(), 1, sz, src) != sz || fnv(a.data(), a.size()) != cb.hOrig)
                {
                    error = T(ingles, "Los datos del juego no coinciden con la traducción: vuelve a elegir la ISO.",
                              "The game data does not match the translation: choose the ISO again.");
                    break;
                }
                b.clear();
                b.reserve(cb.tamNuevo);
                LectorParche lo{par};
                lo.p = cb.ops;
                for (uint32_t o = 0; o < cb.nOps; ++o)
                {
                    if (lo.u8() == 0)
                    {
                        const uint32_t desde = lo.u32(), largo = lo.u32();
                        if (static_cast<uint64_t>(desde) + largo > a.size())
                        {
                            error = kMalParche;
                            break;
                        }
                        b.insert(b.end(), a.begin() + desde, a.begin() + desde + largo);
                    }
                    else
                    {
                        const uint32_t largo = lo.u32();
                        if (!lo.hay(largo))
                        {
                            error = kMalParche;
                            break;
                        }
                        b.insert(b.end(), par.begin() + static_cast<std::ptrdiff_t>(lo.p), par.begin() + static_cast<std::ptrdiff_t>(lo.p + largo));
                        lo.p += largo;
                    }
                }
                if (error.empty() && (b.size() != cb.tamNuevo || fnv(b.data(), b.size()) != cb.hNuevo))
                    error = kMalParche;
                if (!error.empty())
                    break;
                w.escribir(b.data(), b.size());
                tamNuevo = cb.tamNuevo;
            }
            const uint32_t relleno = (2048u - tamNuevo % 2048u) % 2048u;
            w.ceros(relleno);
            const uint32_t pos32 = static_cast<uint32_t>(pos);
            std::memcpy(&info[e + 8], &pos32, 4);
            std::memcpy(&info[e + 12], &tamNuevo, 4);
            pos += static_cast<uint64_t>(tamNuevo) + relleno;
            hecho += sz;
            avance(static_cast<float>(hecho) / static_cast<float>(total));
            if (!w.ok())
                error = T(ingles, "Error al escribir: ¿queda espacio en el disco?", "Write error: is there enough disk space?");
        }
        std::fclose(src);
        const bool cerrado = w.cerrar();
        if (error.empty() && (!cerrado || w.total() != tamImg || w.huella() != hImg))
            error = cerrado ? kMalParche : T(ingles, "Error al escribir: ¿queda espacio en el disco?", "Write error: is there enough disk space?");
        if (error.empty() && fnv(info.data(), info.size()) != hInfoNuevo)
            error = kMalParche;
        if (!error.empty())
        {
            DeleteFileW(imgEsParcial.c_str());
            return error;
        }
        if (!reemplazar(imgEsParcial, imgEs))
            return T(ingles, "No se puede escribir en la carpeta del juego.", "Cannot write to the game folder.");
        if (FILE *f = _wfopen(infoEs.c_str(), L"wb"))
        {
            const bool ok = std::fwrite(info.data(), 1, info.size(), f) == info.size();
            std::fclose(f);
            if (!ok)
                return T(ingles, "Error al escribir game_es\\DIRINFO.BIN.", "Error writing game_es\\DIRINFO.BIN.");
        }
        else
            return T(ingles, "Error al escribir game_es\\DIRINFO.BIN.", "Error writing game_es\\DIRINFO.BIN.");
        // El resto, igual que en ingles: enlaces duros (no ocupan sitio) o copias.
        fase(T(ingles, "Terminando...", "Finishing..."), static_cast<float>(hecho) / static_cast<float>(total));
        for (const FicheroEsperado &e : kFicheros)
        {
            if (std::strcmp(e.nombre, "DIRIMAGE.DAT") == 0 || std::strcmp(e.nombre, "DIRINFO.BIN") == 0)
                continue;
            const std::wstring de = dirJ(0) + ancho(e.nombre), a2 = dirJ(1) + ancho(e.nombre);
            DeleteFileW(a2.c_str());
            if (!CreateHardLinkW(a2.c_str(), de.c_str(), nullptr) && !CopyFileW(de.c_str(), a2.c_str(), FALSE))
                return std::string(T(ingles, "No se puede crear game_es\\", "Cannot create game_es\\")) + e.nombre + ".";
        }
        escribirMarca("spanish", huellaPar);
        return {};
    }

    void trabajar(std::string ruta, int idioma, bool ingles)
    {
        const bool hacerIngles = !inglesListo();
        const bool hacerEspanol = idioma == 1 && (hacerIngles || !espanolListo());
        uint64_t total = 1, hecho = 0;
        if (hacerIngles)
            for (const FicheroEsperado &e : kFicheros)
                total += static_cast<uint64_t>(e.tam);
        if (hacerEspanol)
            total += 708741120u;
        std::string error;
        // Espacio libre: lo que falta por copiar mas un margen.
        ULARGE_INTEGER libre{};
        if (GetDiskFreeSpaceExW(L".", &libre, nullptr, nullptr) && libre.QuadPart < total + (64ull << 20))
        {
            char t[256];
            std::snprintf(t, sizeof t, T(ingles, "No hay espacio suficiente en el disco: hacen falta %.1f GB libres.", "Not enough disk space: %.1f GB free are needed."),
                          static_cast<double>(total + (64ull << 20)) / 1e9);
            error = t;
        }
        if (error.empty() && hacerIngles)
            error = extraer(ruta, ingles, hecho, total);
        if (error.empty() && hacerEspanol)
            error = parchear(ingles, hecho, total);
        std::fprintf(stderr, "[sfn:datos] preparacion %s%s\n", error.empty() ? "terminada" : "con error: ", error.c_str());
        std::lock_guard<std::mutex> l(trabajo().m);
        trabajo().p.estado = error.empty() ? 2 : 3;
        trabajo().p.error = error;
        trabajo().p.progreso = error.empty() ? 1.0f : trabajo().p.progreso;
    }

    // ------------------------------------------------------------------------------------------ registro
    // En modo release, stderr va por una tuberia a un hilo que copia a game.log solo lo util para un aviso de fallo:
    // se quitan los diagnosticos del port ([sfn...]) salvo unos pocos y los mensajes informativos de raylib.
    bool lineaUtil(std::string_view l)
    {
        if (l.rfind("INFO:", 0) == 0)
            return false;
        if (l.rfind("[sfn", 0) != 0)
            return true;
        static const char *kSi[] = {"[sfn:datos]", "[sfn:release]", "[sfn:opciones]", "[sfn:vsync-red]", "[sfn:iopbasura]", "[sfn:gpu] contexto", "[sfn:gs-gpu] ", "[sfn:actualizar]",
                                    // 27-12: sonido y ritmo (una linea cada 5 s): para los avisos de musica entrecortada
                                    "[sfn:audio]", "[sfn:audiohueco]", "[sfn:fps]", "[sfn:cargando]", "[sfn:gpu] OpenGL", "[sfn:gpu] dibujo preparado"};
        for (const char *s : kSi)
            if (l.rfind(s, 0) == 0)
                return true;
        return false;
    }

    void hiloRegistro(HANDLE lectura)
    {
        FILE *log = _wfopen(L"game.log", L"wb");
        std::string pend;
        std::vector<char> buf(1u << 16);
        size_t escritos = 0;
        DWORD n = 0;
        while (ReadFile(lectura, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n > 0)
        {
            pend.append(buf.data(), n);
            size_t ini = 0, fin;
            while ((fin = pend.find('\n', ini)) != std::string::npos)
            {
                const std::string_view l(pend.data() + ini, fin - ini + 1);
                if (log && escritos < (32u << 20) && lineaUtil(l))
                {
                    std::fwrite(l.data(), 1, l.size(), log);
                    escritos += l.size();
                }
                ini = fin + 1;
            }
            pend.erase(0, ini);
            if (log)
                std::fflush(log);
        }
    }
}

bool sfnModoRelease()
{
    static const bool r = []
    {
        std::wstring p = exeRuta();
        const size_t s = p.find_last_of(L"\\/");
        std::wstring n = s == std::wstring::npos ? p : p.substr(s + 1);
        for (wchar_t &c : n)
            c = static_cast<wchar_t>(towlower(c));
        return !n.empty() && n != L"ps2entryrunner.exe";
    }();
    return r;
}

const char *sfnCarpetaJuego(int idioma)
{
    // Version publicada: game\ y game_es\. Arbol de desarrollo: juego\ y juego_es\ (los usan las pruebas y las
    // herramientas), salvo que ya exista game\.
    static const bool ingles = sfnModoRelease() || existeW(L"game\\SLUS_212.06");
    if (ingles)
        return idioma == 1 ? "game_es" : "game";
    return idioma == 1 ? "juego_es" : "juego";
}

// SFN (23-11): ficheros y carpetas con nombre en ingles. Una instalacion anterior se renombra al arrancar (sin pisar
// nada: si el nombre nuevo ya existe, el viejo se deja). Las carpetas del juego solo en la version publicada.
static void sfnMigrarNombres()
{
    auto mover = [](const wchar_t *de, const wchar_t *a)
    {
        if (GetFileAttributesW(de) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(a) == INVALID_FILE_ATTRIBUTES &&
            MoveFileW(de, a))
            std::fprintf(stderr, "[sfn:nombres] %ls -> %ls\n", de, a);
    };
    mover(L"opciones.ini", L"options.ini");
    mover(L"mando.ini", L"controller.ini");
    mover(L"texturas_hd", L"textures_hd");
    mover(L"videos_hd\\subtitulos", L"videos_hd\\subtitles");
    if (!sfnModoRelease())
        return;
    mover(L"juego", L"game");
    mover(L"juego_es", L"game_es");
    mover(L"partidas", L"saves");
    mover(L"datos_juego.ini", L"game_data.ini");
    mover(L"traduccion_es.sfnparche", L"translation_es.sfnpatch");
    DeleteFileW(L"registro.log");
    DeleteFileW(L"registro_anterior.log");
}

void sfnReleaseIniciar()
{
    if (!sfnModoRelease())
    {
        sfnMigrarNombres();
        return;
    }
    // Directorio de trabajo = carpeta del ejecutable (accesos directos, abrir desde otra carpeta...).
    const std::wstring p = exeRuta();
    const size_t s = p.find_last_of(L"\\/");
    if (s != std::wstring::npos)
        SetCurrentDirectoryW(p.substr(0, s).c_str());
    sfnMigrarNombres();
    sfnActualizarAlArrancar(); // 27-12: si venimos de una actualizacion, espera a que se cierre la version anterior
    // Registro filtrado; el de la vez anterior se guarda como game_previous.log (antes registro.log).
    MoveFileExW(L"game.log", L"game_previous.log", MOVEFILE_REPLACE_EXISTING);
    HANDLE lectura = nullptr, escritura = nullptr;
    if (!CreatePipe(&lectura, &escritura, nullptr, 1u << 16))
        return;
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(escritura), _O_WRONLY | _O_BINARY);
    if (fd < 0)
        return;
    // En una aplicacion de ventana stderr puede no tener descriptor: se le da uno (NUL) y se cambia por la tuberia.
    FILE *tmp = nullptr;
    _wfreopen_s(&tmp, L"NUL", L"w", stderr);
    if (_dup2(fd, _fileno(stderr)) != 0)
        return;
    SetStdHandle(STD_ERROR_HANDLE, escritura);
    std::thread(hiloRegistro, lectura).detach();
    std::fprintf(stderr, "[sfn:release] Shining Force Neo (PC) %s\n", estrecho(p).c_str());
    std::fflush(stderr);
}

int sfnIdiomaSistema()
{
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_SPANISH ? 1 : 0;
}

std::string &sfnRutaIso()
{
    static std::string s;
    return s;
}

bool sfnDatosListos(int idioma)
{
    return inglesListo() && (idioma != 1 || espanolListo());
}

std::string sfnElegirIsoDialogo(bool ingles)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    std::vector<wchar_t> buf(32768, L'\0');
    const std::wstring actual = ancho(sfnRutaIso());
    if (!actual.empty() && actual.size() < buf.size())
        std::copy(actual.begin(), actual.end(), buf.begin());
    OPENFILENAMEW o{};
    o.lStructSize = sizeof o;
    o.hwndOwner = GetActiveWindow();
    o.lpstrFilter = ingles ? L"Disc image (*.iso, *.bin, *.img)\0*.iso;*.bin;*.img\0All files (*.*)\0*.*\0\0"
                           : L"Imagen de disco (*.iso, *.bin, *.img)\0*.iso;*.bin;*.img\0Todos los ficheros (*.*)\0*.*\0\0";
    o.lpstrFile = buf.data();
    o.nMaxFile = static_cast<DWORD>(buf.size());
    o.lpstrTitle = ingles ? L"Choose the ISO image of Shining Force Neo (USA)" : L"Elige la imagen ISO de Shining Force Neo (USA)";
    o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY | OFN_EXPLORER;
    if (!GetOpenFileNameW(&o))
        return {};
    return estrecho(buf.data());
}

std::string sfnElegirCopiaJaponesa(bool carpeta, bool ingles)
{
    static std::wstring s_ultima; // carpeta de la ultima eleccion
    std::string r;
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    IFileOpenDialog *d = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d))))
    {
        DWORD op = 0;
        d->GetOptions(&op);
        d->SetOptions(op | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST | (carpeta ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
        d->SetTitle(carpeta ? (ingles ? L"Choose the folder with the files of your Japanese copy of Shining Force Neo" : L"Elige la carpeta con los ficheros de tu copia japonesa de Shining Force Neo")
                            : (ingles ? L"Choose the ISO image of your Japanese copy of Shining Force Neo" : L"Elige la imagen ISO de tu copia japonesa de Shining Force Neo"));
        if (!carpeta)
        {
            const COMDLG_FILTERSPEC tipos[2] = {{ingles ? L"Disc image (*.iso, *.bin, *.img)" : L"Imagen de disco (*.iso, *.bin, *.img)", L"*.iso;*.bin;*.img"},
                                                {ingles ? L"All files (*.*)" : L"Todos los ficheros (*.*)", L"*.*"}};
            d->SetFileTypes(2, tipos);
        }
        IShellItem *ini = nullptr;
        if (!s_ultima.empty() && SUCCEEDED(SHCreateItemFromParsingName(s_ultima.c_str(), nullptr, IID_PPV_ARGS(&ini))))
        {
            d->SetFolder(ini);
            ini->Release();
        }
        IShellItem *it = nullptr;
        if (SUCCEEDED(d->Show(GetActiveWindow())) && SUCCEEDED(d->GetResult(&it)))
        {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p)
            {
                r = estrecho(p);
                s_ultima = std::filesystem::path(p).parent_path().wstring();
                CoTaskMemFree(p);
            }
            it->Release();
        }
        d->Release();
    }
    if (SUCCEEDED(hrCo))
        CoUninitialize();
    return r;
}

std::string sfnComprobarIso(const std::string &iso, bool ingles)
{
    {
        std::lock_guard<std::mutex> l(g_compMtx);
        if (iso == g_compRuta && ingles == g_compIngles)
            return g_compRes;
    }
    const std::string r = comprobar(iso, ingles, nullptr);
    std::lock_guard<std::mutex> l(g_compMtx);
    g_compRuta = iso;
    g_compIngles = ingles;
    g_compRes = r;
    std::fprintf(stderr, "[sfn:datos] ISO %s: %s\n", iso.c_str(), r.empty() ? "correcta" : r.c_str());
    return r;
}

void sfnPrepararIniciar(const std::string &iso, int idioma, bool ingles)
{
    Trabajo &t = trabajo();
    {
        std::lock_guard<std::mutex> l(t.m);
        if (t.p.estado == 1)
            return;
    }
    if (t.hilo.joinable())
        t.hilo.join();
    {
        std::lock_guard<std::mutex> l(t.m);
        t.p = SfnPreparacion{};
        t.p.estado = 1;
        t.p.fase = ingles ? "Checking the ISO..." : "Comprobando la ISO...";
    }
    t.cancelar = false;
    t.hilo = std::thread(trabajar, iso, idioma, ingles);
}

SfnPreparacion sfnPrepararEstado()
{
    std::lock_guard<std::mutex> l(trabajo().m);
    return trabajo().p;
}

void sfnPrepararCancelar()
{
    trabajo().cancelar = true;
    if (trabajo().hilo.joinable())
        trabajo().hilo.join();
}

// ------------------------------------------------------------------------------------------ mejorar version
// SFN (23-11): la pantalla "Mejorar version" del lanzador lanza cada paso de tools\upgrade.ps1 SIN ventana (todo se
// ve en la propia pantalla) y sigue su avance en tools\work\status.txt, que el script reescribe:
//   progress=0.37 / text=<lo que hace, UTF-8> / result=ok|error
// La salida del script y de los programas que lanza (reescaladores, ffmpeg) va a tools\work\upgrade.log; la pantalla
// muestra sus ultimas lineas. El proceso va en un objeto de trabajo para poder cancelarlo con todo lo que haya
// lanzado; el trabajo muere tambien al cerrar el juego (KILL_ON_JOB_CLOSE): al repetir el paso sigue donde lo dejo.
namespace
{
    struct Mejora
    {
        std::mutex m;
        HANDLE proc = nullptr, job = nullptr;
        int paso = -1;
        bool cancelado = false;
        SfnMejoraEstado ultimo;
        double leido = -1.0, leidoLog = -1.0;
    };

    // Ultimas lineas no vacias de tools\work\upgrade.log (separadas por \n o \r, que usan las barras de avance de
    // los programas), sin secuencias ANSI y con los bytes que no sean UTF-8 valido cambiados por '?'.
    std::vector<std::string> colaRegistro(size_t maxLineas)
    {
        std::vector<std::string> r;
        FILE *f = _wfopen(L"tools\\work\\upgrade.log", L"rb");
        if (!f)
            return r;
        _fseeki64(f, 0, SEEK_END);
        const long long tam = _ftelli64(f);
        const long long desde = std::max(0LL, tam - 16384);
        _fseeki64(f, desde, SEEK_SET);
        std::string d(static_cast<size_t>(tam - desde), '\0');
        d.resize(std::fread(d.data(), 1, d.size(), f));
        std::fclose(f);
        std::vector<std::string> lineas;
        std::string l;
        auto cerrar = [&]()
        {
            while (!l.empty() && (l.back() == ' ' || l.back() == '\t'))
                l.pop_back();
            size_t i = 0;
            while (i < l.size() && (l[i] == ' ' || l[i] == '\t'))
                ++i;
            if (i < l.size())
                lineas.push_back(l.substr(i));
            l.clear();
        };
        for (size_t i = (desde > 0 ? d.find('\n') + 1 : 0); i < d.size(); ++i)
        {
            const unsigned char c = static_cast<unsigned char>(d[i]);
            if (c == '\n' || c == '\r')
                cerrar();
            else if (c == 0x1B) // ESC [ ... letra
            {
                if (i + 1 < d.size() && d[i + 1] == '[')
                {
                    i += 2;
                    while (i < d.size() && !std::isalpha(static_cast<unsigned char>(d[i])))
                        ++i;
                }
            }
            else if (c < 0x20)
                l.push_back(' ');
            else if (c < 0x80)
                l.push_back(static_cast<char>(c));
            else
            {
                const size_t n = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
                bool ok = n > 0 && i + n <= d.size();
                for (size_t k = 1; ok && k < n; ++k)
                    ok = (static_cast<unsigned char>(d[i + k]) & 0xC0) == 0x80;
                if (ok)
                {
                    l.append(d, i, n);
                    i += n - 1;
                }
                else
                    l.push_back('?');
            }
            if (l.size() > 400)
                cerrar();
        }
        cerrar();
        const size_t n0 = lineas.size() > maxLineas ? lineas.size() - maxLineas : 0;
        r.assign(lineas.begin() + static_cast<std::ptrdiff_t>(n0), lineas.end());
        return r;
    }
    Mejora &mejora()
    {
        static Mejora m;
        return m;
    }

    void leerEstadoMejora(SfnMejoraEstado &e)
    {
        FILE *f = _wfopen(L"tools\\work\\status.txt", L"rb");
        if (!f)
            return;
        char linea[1024];
        while (std::fgets(linea, sizeof linea, f))
        {
            std::string l(linea);
            while (!l.empty() && (l.back() == '\n' || l.back() == '\r'))
                l.pop_back();
            if (l.size() >= 3 && static_cast<unsigned char>(l[0]) == 0xEF && static_cast<unsigned char>(l[1]) == 0xBB && static_cast<unsigned char>(l[2]) == 0xBF)
                l.erase(0, 3); // BOM de PowerShell
            if (l.rfind("progress=", 0) == 0)
                e.progreso = std::clamp(static_cast<float>(std::atof(l.c_str() + 9)), 0.0f, 1.0f);
            else if (l.rfind("text=", 0) == 0)
                e.texto = l.substr(5);
            else if (l.rfind("result=", 0) == 0)
                e.resultado = l.substr(7);
        }
        std::fclose(f);
    }

    int contar(const std::filesystem::path &dir, const wchar_t *ext, const wchar_t *empieza = L"")
    {
        std::error_code ec;
        int n = 0;
        for (const auto &e : std::filesystem::directory_iterator(dir, ec))
        {
            const std::wstring nom = e.path().filename().wstring();
            if (e.is_regular_file(ec) && e.path().extension() == ext && nom.rfind(empieza, 0) == 0)
                ++n;
        }
        return n;
    }
}

SfnMejoraInstalado sfnMejoraInstalado()
{
    SfnMejoraInstalado r;
    r.scripts = existeW(L"tools\\upgrade.ps1");
    r.herramientas = existeW(L"tools\\bin\\ready.txt");
    r.texturas = contar(L"textures_hd", L".png");
    r.videos = contar(L"videos_hd", L".mp4", L"video_");
    const SfnVocesInfo v = sfnVocesInfo(true);
    r.voces = v.instaladas ? v.voces : 0;
    r.vocesVideos = v.instaladas ? v.videos : 0;
    r.subtitulos = contar(L"videos_hd\\subtitles\\en", L".srt") + contar(L"videos_hd\\subtitles\\es", L".srt");
    // textures_hd\pack_info.txt (lo escribe el script): "mode=quick|full"
    if (FILE *f = _wfopen(L"textures_hd\\pack_info.txt", L"rb"))
    {
        char l[256];
        while (std::fgets(l, sizeof l, f))
            if (std::strncmp(l, "mode=full", 9) == 0)
                r.texturasCompletas = true;
        std::fclose(f);
    }
    return r;
}

bool sfnMejoraIniciar(int paso, int modo, bool ingles, std::string &error, const std::string &origen)
{
    Mejora &mj = mejora();
    std::lock_guard<std::mutex> lk(mj.m);
    if (mj.proc)
    {
        error = ingles ? "Another step is already running." : "Ya hay otro paso en marcha.";
        return false;
    }
    if (!existeW(L"tools\\upgrade.ps1"))
    {
        error = ingles ? "The tools folder is missing (tools\\upgrade.ps1). Unzip the whole download again."
                       : "Falta la carpeta tools (tools\\upgrade.ps1). Vuelve a descomprimir toda la descarga.";
        return false;
    }
    static const wchar_t *kPasos[] = {L"tools", L"textures", L"videos", L"subtitles", L"voices"};
    std::error_code ec;
    std::filesystem::create_directories(L"tools\\work", ec);
    DeleteFileW(L"tools\\work\\status.txt");
    MoveFileExW(L"tools\\work\\upgrade.log", L"tools\\work\\upgrade_previous.log", MOVEFILE_REPLACE_EXISTING);
    std::wstring cmd = std::wstring(L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"tools\\upgrade.ps1\" -Launcher -Step ") +
                       kPasos[std::clamp(paso, 0, kSfnPasos - 1)] + L" -Mode " + (modo == kSfnTexReparar ? L"repair" : modo == kSfnTexCompleta ? L"full" : L"quick") + L" -Language " + (ingles ? L"en" : L"es");
    if (paso == kSfnPasoVoces)
    {
        std::wstring o = ancho(origen);
        o.erase(std::remove(o.begin(), o.end(), L'"'), o.end());
        if (!o.empty() && o.back() == L'\\')
            o += L'.'; // "D:\" cerraria mal las comillas
        cmd += L" -Source \"" + o + L"\"";
    }
    std::vector<wchar_t> linea(cmd.begin(), cmd.end());
    linea.push_back(L'\0');
    // Salida (y errores) al registro; entrada vacia. Solo se heredan estos dos ficheros.
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE hLog = CreateFileW(L"tools\\work\\upgrade.log", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (hLog == INVALID_HANDLE_VALUE || hNul == INVALID_HANDLE_VALUE)
    {
        if (hLog != INVALID_HANDLE_VALUE)
            CloseHandle(hLog);
        if (hNul != INVALID_HANDLE_VALUE)
            CloseHandle(hNul);
        error = ingles ? "Could not create tools\\work\\upgrade.log." : "No se ha podido crear tools\\work\\upgrade.log.";
        return false;
    }
    HANDLE heredar[2] = {hLog, hNul};
    SIZE_T tamAtr = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &tamAtr);
    std::vector<unsigned char> atrMem(tamAtr);
    auto *atr = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(atrMem.data());
    const bool conLista = InitializeProcThreadAttributeList(atr, 1, 0, &tamAtr) &&
                          UpdateProcThreadAttribute(atr, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, heredar, sizeof heredar, nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = hNul;
    si.StartupInfo.hStdOutput = hLog;
    si.StartupInfo.hStdError = hLog;
    si.lpAttributeList = conLista ? atr : nullptr;
    PROCESS_INFORMATION pi{};
    const DWORD banderas = CREATE_NO_WINDOW | CREATE_SUSPENDED | (conLista ? EXTENDED_STARTUPINFO_PRESENT : 0);
    const BOOL lanzado = CreateProcessW(nullptr, linea.data(), nullptr, nullptr, TRUE, banderas, nullptr, nullptr, &si.StartupInfo, &pi);
    if (conLista)
        DeleteProcThreadAttributeList(atr);
    CloseHandle(hLog);
    CloseHandle(hNul);
    if (!lanzado)
    {
        error = ingles ? "Could not start PowerShell." : "No se ha podido abrir PowerShell.";
        return false;
    }
    mj.job = CreateJobObjectW(nullptr, nullptr);
    if (mj.job)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(mj.job, JobObjectExtendedLimitInformation, &li, sizeof li);
        if (!AssignProcessToJobObject(mj.job, pi.hProcess))
        {
            CloseHandle(mj.job);
            mj.job = nullptr;
        }
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    mj.proc = pi.hProcess;
    mj.paso = paso;
    mj.cancelado = false;
    mj.ultimo = SfnMejoraEstado{};
    mj.ultimo.enCurso = true;
    mj.ultimo.paso = paso;
    mj.ultimo.inicio = static_cast<double>(GetTickCount64()) / 1000.0;
    mj.leido = mj.leidoLog = -1.0;
    std::fprintf(stderr, "[sfn:mejora] paso %d (%s) iniciado\n", paso, modo == kSfnTexCompleta ? "completo" : "rapido");
    return true;
}

SfnMejoraEstado sfnMejoraEstado()
{
    Mejora &mj = mejora();
    std::lock_guard<std::mutex> lk(mj.m);
    if (!mj.proc)
        return mj.ultimo;
    const double ahora = static_cast<double>(GetTickCount64()) / 1000.0;
    const bool acabado = WaitForSingleObject(mj.proc, 0) == WAIT_OBJECT_0;
    if (acabado || ahora - mj.leido > 0.25)
    {
        mj.leido = ahora;
        leerEstadoMejora(mj.ultimo);
    }
    if (acabado || ahora - mj.leidoLog > 0.5)
    {
        mj.leidoLog = ahora;
        mj.ultimo.registro = colaRegistro(4);
    }
    mj.ultimo.segundos = ahora - mj.ultimo.inicio;
    if (acabado)
    {
        DWORD codigo = 1;
        GetExitCodeProcess(mj.proc, &codigo);
        CloseHandle(mj.proc);
        mj.proc = nullptr;
        if (mj.job)
        {
            CloseHandle(mj.job);
            mj.job = nullptr;
        }
        mj.ultimo.enCurso = false;
        mj.ultimo.fin = mj.cancelado ? 3 : (codigo == 0 && mj.ultimo.resultado == "ok") ? 1 : 2;
        std::fprintf(stderr, "[sfn:mejora] paso %d terminado: %d (codigo %lu)\n", mj.paso, mj.ultimo.fin, static_cast<unsigned long>(codigo));
    }
    return mj.ultimo;
}

void sfnMejoraCancelar()
{
    Mejora &mj = mejora();
    std::lock_guard<std::mutex> lk(mj.m);
    if (!mj.proc)
        return;
    mj.cancelado = true;
    if (mj.job)
        TerminateJobObject(mj.job, 1);
    else
        TerminateProcess(mj.proc, 1);
}

// ------------------------------------------------------------------------------------------ tarjeta grafica
// SFN (23-11): para elegir las opciones de imagen la primera vez segun el equipo (ver sfn_options.cpp). DXGI se carga
// a mano (sin enlazar dxgi.lib); no hace falta ventana ni contexto de OpenGL.
namespace
{
    std::string minusculas(std::string s)
    {
        for (char &c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    bool esIntegrada(unsigned fabricante, const std::string &nombre, unsigned long long memMB)
    {
        const std::string n = minusculas(nombre);
        if (fabricante == 0x8086) // Intel: solo las Arc son dedicadas
            return n.find("arc") == std::string::npos;
        if (fabricante == 0x1002) // AMD: las de los procesadores se llaman "Radeon(TM) Graphics", "Vega 8 Graphics", "780M"...
            return n.find("rx") == std::string::npos && n.find("pro") == std::string::npos && n.find("fire") == std::string::npos &&
                   (memMB < 1024 || n.find("graphics") != std::string::npos);
        return memMB < 512;
    }

    int nivelDe(const SfnTarjeta &t)
    {
        if (t.integrada)
            return 0;
        if (t.memoriaMB < 3800) // las de 4 GB dicen algo menos de 4096
            return 1;
        const std::string n = minusculas(t.nombre);
        const bool moderna = n.find("rtx") != std::string::npos || n.find("arc") != std::string::npos ||
                             n.find("rx 6") != std::string::npos || n.find("rx 7") != std::string::npos ||
                             n.find("rx 9") != std::string::npos;
        return (t.memoriaMB >= 7600 && moderna) ? 3 : 2;
    }
}

SfnTarjeta sfnTarjetaGrafica()
{
    SfnTarjeta r;
    if (FILE *f = std::fopen("sfn_perfil_simular.txt", "r"))
        {
            char l[256] = {};
            if (std::fgets(l, sizeof l, f))
            {
                std::string s(l);
                while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
                    s.pop_back();
                const size_t a = s.find('|'), b = a == std::string::npos ? a : s.find('|', a + 1);
                if (b != std::string::npos)
                {
                    r.nombre = s.substr(0, a);
                    r.fabricante = static_cast<unsigned>(std::strtoul(s.substr(a + 1, b - a - 1).c_str(), nullptr, 16));
                    r.memoriaMB = std::strtoull(s.substr(b + 1).c_str(), nullptr, 10);
                    r.integrada = esIntegrada(r.fabricante, r.nombre, r.memoriaMB);
                    r.encontrada = true;
                    r.nivel = nivelDe(r);
                }
            }
            std::fclose(f);
            if (r.encontrada)
                return r;
        }
    HMODULE dll = LoadLibraryW(L"dxgi.dll");
    if (!dll)
        return r;
    using Crear = HRESULT(WINAPI *)(REFIID, void **);
    auto crear = reinterpret_cast<Crear>(reinterpret_cast<void *>(GetProcAddress(dll, "CreateDXGIFactory1")));
    IDXGIFactory1 *fab = nullptr;
    if (crear && SUCCEEDED(crear(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&fab))) && fab)
    {
        SfnTarjeta integrada;
        IDXGIAdapter1 *ad = nullptr;
        for (UINT i = 0; fab->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 d{};
            const bool ok = SUCCEEDED(ad->GetDesc1(&d));
            ad->Release();
            if (!ok || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.VendorId == 0x1414) // 0x1414: Microsoft Basic Render
                continue;
            SfnTarjeta t;
            t.nombre = estrecho(d.Description);
            t.fabricante = d.VendorId;
            t.memoriaMB = static_cast<unsigned long long>(d.DedicatedVideoMemory) / (1024ull * 1024ull);
            t.integrada = esIntegrada(t.fabricante, t.nombre, t.memoriaMB);
            t.encontrada = true;
            if (t.integrada)
            {
                if (!integrada.encontrada)
                    integrada = t;
            }
            else if (!r.encontrada || t.memoriaMB > r.memoriaMB)
                r = t;
        }
        fab->Release();
        if (!r.encontrada)
            r = integrada;
    }
    FreeLibrary(dll);
    if (r.encontrada)
        r.nivel = nivelDe(r);
    return r;
}
