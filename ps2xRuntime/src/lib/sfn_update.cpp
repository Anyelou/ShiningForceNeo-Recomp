// SFN (27-12): actualizador del port. Ver include/sfn_update.h. Usa windows.h: no incluye raylib (choca con sus nombres).
//
// Pasos: 1) GET a la API de GitHub (ultima version, su zip, tamano y SHA-256); 2) descarga a update\download.zip y
// comprobacion; 3) descompresion en update\new con el tar.exe de Windows; 4) cambio de ficheros: el viejo pasa a
// update\previous\ y el nuevo ocupa su sitio. Windows deja renombrar un .exe o una .dll en uso, asi que no hace falta
// ningun programa aparte. Si algo falla a mitad, se deshace lo hecho.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include "sfn_diag.h"
#include "sfn_update.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace fs = std::filesystem;

namespace
{
    const char *const kApi = "https://api.github.com/repos/Anyelou/ShiningForceNeo-Recomp/releases/latest";
    const char *const kDescargas = "https://github.com/Anyelou/ShiningForceNeo-Recomp/releases/download/";
    const wchar_t *const kExe = L"ShiningForceNeo.exe";
    const wchar_t *const kZip = L"update\\download.zip";
    const wchar_t *const kNuevo = L"update\\new";
    const wchar_t *const kAnterior = L"update\\previous";
    const wchar_t *const kVarPid = L"SFN_UPDATED_FROM_PID";
    constexpr uint64_t kMaxZip = 1024ull << 20;

    // Datos del jugador: aunque un zip los trajera, no se tocan.
    const wchar_t *const kIntocables[] = {L"saves", L"game", L"game_es", L"textures_hd", L"videos_hd", L"voices_jp", L"update",
                                          L"options.ini", L"controller.ini", L"game_data.ini", L"game.log", L"game_previous.log"};

    struct Origen
    {
        std::string api = kApi, descargas = kDescargas, version = SFN_VERSION;
        bool prueba = false;
    };

    // Solo en la version de desarrollo (SFN_DIAG): sfn_actualizar_prueba.txt con tres lineas (direccion de la API,
    // comienzo de las descargas y version que se finge) para probar con un servidor local.
    const Origen &origen()
    {
        static const Origen o = []
        {
            Origen r;
#if SFN_DIAG
            if (FILE *f = std::fopen("sfn_actualizar_prueba.txt", "r"))
            {
                char a[512] = {}, d[512] = {}, v[64] = {};
                if (std::fscanf(f, "%511s %511s %63s", a, d, v) == 3)
                {
                    r.api = a;
                    r.descargas = d;
                    r.version = v;
                    r.prueba = true;
                }
                std::fclose(f);
            }
#endif
            return r;
        }();
        return o;
    }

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

    std::wstring minusculas(std::wstring s)
    {
        for (wchar_t &c : s)
            c = static_cast<wchar_t>(towlower(c));
        return s;
    }

    std::wstring rutaExe()
    {
        std::vector<wchar_t> b(32768);
        const DWORD n = GetModuleFileNameW(nullptr, b.data(), static_cast<DWORD>(b.size()));
        return std::wstring(b.data(), n);
    }

    // ------------------------------------------------------------------------------------------ versiones
    // "1.02" -> {"1", "02"}. La primera parte se compara como numero y las demas como decimales, porque las versiones
    // van 1.0, 1.01, 1.02, 1.1: "1.1" es mas nueva que "1.02".
    std::vector<std::string> partes(const std::string &v)
    {
        std::vector<std::string> r(1);
        for (const char c : v)
        {
            if (c == '.')
                r.emplace_back();
            else if (std::isdigit(static_cast<unsigned char>(c)))
                r.back().push_back(c);
            else
                return {};
        }
        for (const std::string &p : r)
            if (p.empty() || p.size() > 6)
                return {};
        return r;
    }

    // >0 si a es mas nueva que b. 'valida' queda en false si alguna no es una version.
    int comparar(const std::string &a, const std::string &b, bool &valida)
    {
        std::vector<std::string> x = partes(a), y = partes(b);
        valida = !x.empty() && !y.empty();
        if (!valida)
            return 0;
        const int d = std::atoi(x[0].c_str()) - std::atoi(y[0].c_str());
        if (d)
            return d;
        const size_t n = std::max(x.size(), y.size());
        x.resize(n, "0");
        y.resize(n, "0");
        for (size_t i = 1; i < n; ++i)
        {
            const size_t l = std::max(x[i].size(), y[i].size());
            x[i].resize(l, '0');
            y[i].resize(l, '0');
            const int c = x[i].compare(y[i]);
            if (c)
                return c;
        }
        return 0;
    }

    // ------------------------------------------------------------------------------------------ JSON
    // Lo justo para leer la respuesta de GitHub.
    struct Json
    {
        enum Tipo { Nulo, Logico, Numero, Texto, Lista, Objeto } tipo = Nulo;
        std::string texto; // Texto; en Numero y Logico, tal como venia escrito
        std::vector<Json> lista;
        std::vector<std::pair<std::string, Json>> objeto;
        const Json *campo(const char *k) const
        {
            for (const auto &p : objeto)
                if (p.first == k)
                    return &p.second;
            return nullptr;
        }
        std::string cadena(const char *k) const
        {
            const Json *j = campo(k);
            return j && j->tipo == Texto ? j->texto : std::string();
        }
    };

    class LectorJson
    {
    public:
        explicit LectorJson(const std::string &s) : m_s(s) {}
        bool leer(Json &j) { return valor(j, 0); }

    private:
        const std::string &m_s;
        size_t m_p = 0;
        void blancos()
        {
            while (m_p < m_s.size() && (m_s[m_p] == ' ' || m_s[m_p] == '\n' || m_s[m_p] == '\r' || m_s[m_p] == '\t'))
                ++m_p;
        }
        bool come(char c)
        {
            blancos();
            if (m_p >= m_s.size() || m_s[m_p] != c)
                return false;
            ++m_p;
            return true;
        }
        static void utf8(std::string &o, unsigned c)
        {
            if (c < 0x80)
                o.push_back(static_cast<char>(c));
            else if (c < 0x800)
            {
                o.push_back(static_cast<char>(0xC0 | (c >> 6)));
                o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            }
            else
            {
                o.push_back(static_cast<char>(0xE0 | (c >> 12)));
                o.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
                o.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            }
        }
        bool cadena(std::string &o)
        {
            if (!come('"'))
                return false;
            while (m_p < m_s.size())
            {
                const char c = m_s[m_p++];
                if (c == '"')
                    return true;
                if (c != '\\')
                {
                    o.push_back(c);
                    continue;
                }
                if (m_p >= m_s.size())
                    return false;
                const char e = m_s[m_p++];
                switch (e)
                {
                case 'n': o.push_back('\n'); break;
                case 't': o.push_back('\t'); break;
                case 'r': o.push_back('\r'); break;
                case 'b': o.push_back('\b'); break;
                case 'f': o.push_back('\f'); break;
                case 'u':
                    if (m_p + 4 > m_s.size())
                        return false;
                    utf8(o, static_cast<unsigned>(std::strtoul(m_s.substr(m_p, 4).c_str(), nullptr, 16)));
                    m_p += 4;
                    break;
                default: o.push_back(e); break; // \" \\ \/
                }
            }
            return false;
        }
        bool valor(Json &j, int nivel)
        {
            blancos();
            if (m_p >= m_s.size() || nivel > 32)
                return false;
            const char c = m_s[m_p];
            if (c == '"')
            {
                j.tipo = Json::Texto;
                return cadena(j.texto);
            }
            if (c == '{')
            {
                ++m_p;
                j.tipo = Json::Objeto;
                if (come('}'))
                    return true;
                do
                {
                    std::pair<std::string, Json> p;
                    blancos();
                    if (!cadena(p.first) || !come(':') || !valor(p.second, nivel + 1))
                        return false;
                    j.objeto.push_back(std::move(p));
                } while (come(','));
                return come('}');
            }
            if (c == '[')
            {
                ++m_p;
                j.tipo = Json::Lista;
                if (come(']'))
                    return true;
                do
                {
                    Json v;
                    if (!valor(v, nivel + 1))
                        return false;
                    j.lista.push_back(std::move(v));
                } while (come(','));
                return come(']');
            }
            const size_t ini = m_p;
            while (m_p < m_s.size() && (std::isalnum(static_cast<unsigned char>(m_s[m_p])) || std::strchr("+-.", m_s[m_p])))
                ++m_p;
            if (m_p == ini)
                return false;
            j.texto = m_s.substr(ini, m_p - ini);
            j.tipo = j.texto == "null" ? Json::Nulo : (j.texto == "true" || j.texto == "false") ? Json::Logico : Json::Numero;
            return true;
        }
    };

    // ------------------------------------------------------------------------------------------ SHA-256
    class Sha256
    {
    public:
        Sha256()
        {
            if (BCryptOpenAlgorithmProvider(&m_alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
                m_ok = BCryptCreateHash(m_alg, &m_h, nullptr, 0, nullptr, 0, 0) == 0;
        }
        ~Sha256()
        {
            if (m_h)
                BCryptDestroyHash(m_h);
            if (m_alg)
                BCryptCloseAlgorithmProvider(m_alg, 0);
        }
        Sha256(const Sha256 &) = delete;
        Sha256 &operator=(const Sha256 &) = delete;
        void sumar(const void *d, size_t n)
        {
            m_ok = m_ok && BCryptHashData(m_h, static_cast<PUCHAR>(const_cast<void *>(d)), static_cast<ULONG>(n), 0) == 0;
        }
        std::string fin()
        {
            unsigned char r[32];
            if (!m_ok || BCryptFinishHash(m_h, r, sizeof r, 0) != 0)
                return {};
            std::string s;
            char t[3];
            for (const unsigned char b : r)
            {
                std::snprintf(t, sizeof t, "%02x", b);
                s += t;
            }
            return s;
        }

    private:
        BCRYPT_ALG_HANDLE m_alg = nullptr;
        BCRYPT_HASH_HANDLE m_h = nullptr;
        bool m_ok = false;
    };

    // ------------------------------------------------------------------------------------------ red
    struct Asa
    {
        HINTERNET h = nullptr;
        ~Asa()
        {
            if (h)
                WinHttpCloseHandle(h);
        }
    };

    // GET. 'recibir' va recibiendo los trozos; si devuelve false se corta. Devuelve el codigo HTTP, 0 si no hubo
    // respuesta (el motivo, en 'error': codigo de Windows) o -1 si lo corto 'recibir' o se corto la conexion.
    int pedir(const std::string &url, DWORD &error, const std::function<bool(const char *, DWORD)> &recibir)
    {
        error = 0;
        const std::wstring w = ancho(url);
        URL_COMPONENTS u{};
        u.dwStructSize = sizeof u;
        wchar_t host[256] = {};
        std::vector<wchar_t> camino(4096, L'\0');
        u.lpszHostName = host;
        u.dwHostNameLength = 255;
        u.lpszUrlPath = camino.data();
        u.dwUrlPathLength = static_cast<DWORD>(camino.size() - 1);
        if (!WinHttpCrackUrl(w.c_str(), 0, 0, &u) || (u.nScheme != INTERNET_SCHEME_HTTPS && !origen().prueba))
        {
            error = ERROR_WINHTTP_INVALID_URL;
            return 0;
        }
        Asa ses, con, pet;
        const std::wstring agente = ancho(std::string("ShiningForceNeo-Recomp/") + SFN_VERSION); // GitHub lo exige; nada del jugador
        ses.h = WinHttpOpen(agente.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses.h) // Windows 8 o anterior
            ses.h = WinHttpOpen(agente.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (ses.h)
        {
            WinHttpSetTimeouts(ses.h, 10000, 10000, 15000, 15000);
            con.h = WinHttpConnect(ses.h, host, u.nPort, 0);
        }
        if (con.h)
            pet.h = WinHttpOpenRequest(con.h, L"GET", camino.data(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
        if (!pet.h || !WinHttpSendRequest(pet.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(pet.h, nullptr))
        {
            error = GetLastError();
            return 0;
        }
        DWORD codigo = 0, n = sizeof codigo;
        WinHttpQueryHeaders(pet.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &codigo, &n, WINHTTP_NO_HEADER_INDEX);
        if (codigo != 200)
            return static_cast<int>(codigo);
        std::vector<char> buf(1u << 16);
        for (;;)
        {
            DWORD leido = 0;
            if (!WinHttpReadData(pet.h, buf.data(), static_cast<DWORD>(buf.size()), &leido))
            {
                error = GetLastError();
                return -1;
            }
            if (leido == 0)
                return 200;
            if (!recibir(buf.data(), leido))
                return -1;
        }
    }

    // ------------------------------------------------------------------------------------------ trabajo
    struct Trabajo
    {
        std::mutex m;
        SfnActualizacion a;
        std::string url, huella; // del zip de la version nueva
        uint64_t tam = 0;
        std::atomic<bool> cancelar{false};
        std::thread hilo;
    };
    // Nunca se destruye: al salir, un std::thread sin recoger terminaria el programa con error.
    Trabajo &trabajo()
    {
        static Trabajo *t = new Trabajo;
        return *t;
    }

    bool trabajando(int fase)
    {
        return fase == kSfnActBuscando || fase == kSfnActDescargando || fase == kSfnActExtrayendo || fase == kSfnActInstalando;
    }

    void ponerFase(int fase, float progreso = 0.0f)
    {
        std::lock_guard<std::mutex> l(trabajo().m);
        trabajo().a.fase = fase;
        trabajo().a.progreso = progreso;
    }

    // Final con error; vacio = cancelado por el jugador (vuelve a "nada").
    void acabar(const std::string &error)
    {
        std::fprintf(stderr, "[sfn:actualizar] %s\n", error.empty() ? "cancelado" : error.c_str());
        std::lock_guard<std::mutex> l(trabajo().m);
        trabajo().a.fase = error.empty() ? kSfnActNada : kSfnActError;
        trabajo().a.error = error;
    }

    const char *T(bool ingles, const char *es, const char *en) { return ingles ? en : es; }

    std::string errorRed(bool ingles, int codigo, DWORD win)
    {
        char t[256];
        if (codigo > 0)
            std::snprintf(t, sizeof t, T(ingles, "GitHub no ha dado la información (respuesta %d). Prueba otra vez dentro de un rato.",
                                         "GitHub did not give the information (answer %d). Try again later."), codigo);
        else
            std::snprintf(t, sizeof t, T(ingles, "No se ha podido conectar con GitHub. Mira que haya conexión a Internet y prueba otra vez. (%lu)",
                                         "Could not connect to GitHub. Check the Internet connection and try again. (%lu)"), static_cast<unsigned long>(win));
        return t;
    }

    void hiloBuscar(bool ingles)
    {
        std::string cuerpo;
        DWORD win = 0;
        const int codigo = pedir(origen().api, win, [&](const char *d, DWORD n)
                                 {
                                     cuerpo.append(d, n);
                                     return !trabajo().cancelar && cuerpo.size() < (4u << 20);
                                 });
        if (trabajo().cancelar)
            return acabar({});
        if (codigo != 200)
            return acabar(errorRed(ingles, codigo, win));
        const char *noEntiendo = T(ingles, "La respuesta de GitHub no se entiende. Mira la página del proyecto por si hay una versión nueva.",
                                   "GitHub's answer could not be understood. Check the project page for a new version.");
        Json j;
        if (!LectorJson(cuerpo).leer(j) || j.tipo != Json::Objeto)
            return acabar(noEntiendo);
        std::string v = j.cadena("tag_name");
        if (!v.empty() && (v[0] == 'v' || v[0] == 'V'))
            v.erase(0, 1);
        bool valida = false;
        const int c = comparar(v, sfnVersionActual(), valida);
        if (!valida)
            return acabar(noEntiendo);
        std::fprintf(stderr, "[sfn:actualizar] esta version %s, en GitHub %s\n", sfnVersionActual().c_str(), v.c_str());
        if (c <= 0)
        {
            std::lock_guard<std::mutex> l(trabajo().m);
            trabajo().a.version = v;
            trabajo().a.fase = kSfnActAlDia;
            return;
        }
        std::string url, huella;
        uint64_t tam = 0;
        if (const Json *as = j.campo("assets"))
            for (const Json &a : as->lista)
            {
                const std::string n = a.cadena("name"), h = a.cadena("digest"), d = a.cadena("browser_download_url");
                const Json *s = a.campo("size");
                if (n.rfind("ShiningForceNeo-PC-", 0) != 0 || n.size() < 4 || n.compare(n.size() - 4, 4, ".zip") != 0)
                    continue;
                if (h.rfind("sha256:", 0) != 0 || h.size() != 7 + 64 || d.rfind(origen().descargas, 0) != 0 || !s)
                    continue;
                url = d;
                huella = h.substr(7);
                tam = std::strtoull(s->texto.c_str(), nullptr, 10);
                break;
            }
        if (url.empty() || tam == 0 || tam > kMaxZip)
            return acabar(noEntiendo);
        std::lock_guard<std::mutex> l(trabajo().m);
        trabajo().url = url;
        trabajo().huella = huella;
        trabajo().tam = tam;
        trabajo().a.version = v;
        trabajo().a.megas = static_cast<double>(tam) / 1048576.0;
        trabajo().a.fase = kSfnActHayNueva;
    }

    // Descomprime update\download.zip en update\new con el tar.exe de Windows (10 y 11). Rutas relativas: asi da igual
    // que la carpeta del juego tenga acentos u otros alfabetos.
    bool descomprimir(DWORD &codigo)
    {
        codigo = ~0u;
        wchar_t sis[MAX_PATH] = {};
        GetSystemDirectoryW(sis, MAX_PATH);
        const std::wstring tar = std::wstring(sis) + L"\\tar.exe";
        std::wstring cmd = L"\"" + tar + L"\" -xf update/download.zip -C update/new";
        cmd.push_back(L'\0');
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            codigo = GetLastError();
            return false;
        }
        CloseHandle(pi.hThread);
        while (WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT)
            if (trabajo().cancelar)
                TerminateProcess(pi.hProcess, 1);
        GetExitCodeProcess(pi.hProcess, &codigo);
        CloseHandle(pi.hProcess);
        return codigo == 0;
    }

    void borrarDescarga()
    {
        std::error_code ec;
        fs::remove(kZip, ec);
        fs::remove_all(kNuevo, ec);
        fs::remove(L"update", ec); // solo si ha quedado vacia
    }

    struct Cambio
    {
        fs::path destino, nuevo, anterior;
        bool habia = false;
    };

    // Cambia los ficheros. Si uno falla, deshace los anteriores. Devuelve "" si todo ha ido bien.
    std::string cambiarFicheros(bool ingles)
    {
        std::error_code ec;
        const std::wstring exe = rutaExe();
        const std::wstring nombreExe = exe.substr(exe.find_last_of(L"\\/") + 1);
        std::vector<Cambio> cs;
        for (fs::recursive_directory_iterator it(kNuevo, ec), fin; !ec && it != fin; it.increment(ec))
        {
            if (!it->is_regular_file(ec))
                continue;
            fs::path rel = it->path().lexically_relative(kNuevo);
            const std::wstring primero = minusculas(rel.begin()->wstring());
            if (std::any_of(std::begin(kIntocables), std::end(kIntocables), [&](const wchar_t *n) { return primero == n; }))
                continue;
            Cambio c;
            c.nuevo = it->path();
            c.anterior = fs::path(kAnterior) / rel;
            c.destino = minusculas(rel.wstring()) == minusculas(kExe) ? fs::path(nombreExe) : rel; // el jugador puede haberlo renombrado
            cs.push_back(c);
        }
        const char *incompleta = T(ingles, "La versión descargada no está completa. No se ha cambiado nada.", "The downloaded version is not complete. Nothing has been changed.");
        if (ec || !fs::is_regular_file(fs::path(kNuevo) / kExe, ec) || !fs::is_regular_file(fs::path(kNuevo) / L"translation_es.sfnpatch", ec))
            return incompleta;
        // El programa, el ultimo: si se va la luz a mitad, el que hay sigue siendo el de antes.
        std::stable_partition(cs.begin(), cs.end(), [&](const Cambio &c) { return c.destino != fs::path(nombreExe); });

        fs::remove_all(kAnterior, ec); // la de la actualizacion anterior
        size_t hechos = 0;
        DWORD error = 0;
        std::wstring culpable;
        for (; hechos < cs.size(); ++hechos)
        {
            Cambio &c = cs[hechos];
            c.habia = GetFileAttributesW(c.destino.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (c.habia)
            {
                fs::create_directories(c.anterior.parent_path(), ec);
                if (!MoveFileExW(c.destino.c_str(), c.anterior.c_str(), MOVEFILE_REPLACE_EXISTING))
                {
                    error = GetLastError();
                    culpable = c.destino.wstring();
                    break;
                }
            }
            else if (c.destino.has_parent_path())
                fs::create_directories(c.destino.parent_path(), ec);
            if (!MoveFileExW(c.nuevo.c_str(), c.destino.c_str(), MOVEFILE_WRITE_THROUGH))
            {
                error = GetLastError();
                culpable = c.destino.wstring();
                if (c.habia)
                    MoveFileExW(c.anterior.c_str(), c.destino.c_str(), 0);
                break;
            }
        }
        if (hechos == cs.size())
            return {};
        bool deshecho = true;
        while (hechos > 0)
        {
            const Cambio &c = cs[--hechos];
            if (!MoveFileExW(c.destino.c_str(), c.nuevo.c_str(), MOVEFILE_REPLACE_EXISTING) ||
                (c.habia && !MoveFileExW(c.anterior.c_str(), c.destino.c_str(), MOVEFILE_REPLACE_EXISTING)))
                deshecho = false;
        }
        std::fprintf(stderr, "[sfn:actualizar] no se pudo cambiar %s (%lu); deshecho: %s\n", estrecho(culpable).c_str(),
                     static_cast<unsigned long>(error), deshecho ? "si" : "NO");
        char t[512];
        std::snprintf(t, sizeof t,
                      deshecho ? T(ingles, "No se ha podido cambiar el fichero %s (%lu). Todo ha quedado como estaba. Cierra otros programas que lo usen y prueba otra vez.",
                                   "The file %s could not be replaced (%lu). Everything is as it was. Close other programs using it and try again.")
                               : T(ingles, "No se ha podido cambiar el fichero %s (%lu). Descarga la versión nueva a mano y descomprímela en esta carpeta: tus partidas no se tocan.",
                                   "The file %s could not be replaced (%lu). Download the new version by hand and unzip it into this folder: your saves are not touched."),
                      estrecho(culpable).c_str(), static_cast<unsigned long>(error));
        return t;
    }

    void hiloInstalar(bool ingles)
    {
        std::string url, huella;
        uint64_t tam = 0;
        {
            std::lock_guard<std::mutex> l(trabajo().m);
            url = trabajo().url;
            huella = trabajo().huella;
            tam = trabajo().tam;
        }
        auto fallo = [](const std::string &e)
        {
            borrarDescarga();
            acabar(e);
        };
        std::error_code ec;
        borrarDescarga();
        fs::create_directories(L"update", ec);
        FILE *f = _wfopen(kZip, L"wb");
        if (!f)
            return fallo(T(ingles, "No se puede escribir en la carpeta del juego. Muévela a otro sitio (por ejemplo, Documentos) y prueba otra vez.",
                           "The game folder cannot be written to. Move it somewhere else (for example, Documents) and try again."));
        ULARGE_INTEGER libre{};
        if (GetDiskFreeSpaceExW(L".", &libre, nullptr, nullptr) && libre.QuadPart < tam * 8)
        {
            std::fclose(f);
            char t[200];
            std::snprintf(t, sizeof t, T(ingles, "No hay espacio suficiente en el disco: hacen falta %.0f MB libres.", "Not enough disk space: %.0f MB free are needed."),
                          static_cast<double>(tam * 8) / 1048576.0);
            return fallo(t);
        }
        // ---- descarga
        Sha256 sha;
        uint64_t van = 0;
        bool disco = true;
        DWORD win = 0;
        const int codigo = pedir(url, win, [&](const char *d, DWORD n)
                                 {
                                     if (trabajo().cancelar || van + n > tam)
                                         return false;
                                     disco = std::fwrite(d, 1, n, f) == n;
                                     sha.sumar(d, n);
                                     van += n;
                                     ponerFase(kSfnActDescargando, static_cast<float>(static_cast<double>(van) / static_cast<double>(tam)));
                                     return disco;
                                 });
        disco = std::fclose(f) == 0 && disco;
        if (trabajo().cancelar)
            return fallo({});
        if (!disco)
            return fallo(T(ingles, "No se ha podido guardar la descarga. Mira que quede espacio en el disco.", "The download could not be saved. Check that there is free disk space."));
        if (codigo != 200 && van == 0)
            return fallo(errorRed(ingles, codigo, win));
        const std::string mia = sha.fin();
        if (codigo != 200 || van != tam || mia != huella)
        {
            std::fprintf(stderr, "[sfn:actualizar] descarga mala: %llu de %llu bytes, sha256 %s\n", static_cast<unsigned long long>(van), static_cast<unsigned long long>(tam), mia.c_str());
            return fallo(T(ingles, "La descarga no ha llegado bien. No se ha cambiado nada: prueba otra vez.", "The download did not arrive correctly. Nothing has been changed: try again."));
        }
        // ---- descompresion
        ponerFase(kSfnActExtrayendo, 1.0f);
        fs::create_directories(kNuevo, ec);
        DWORD tar = 0;
        const bool bien = descomprimir(tar);
        if (trabajo().cancelar)
            return fallo({});
        if (!bien)
        {
            char t[256];
            std::snprintf(t, sizeof t, T(ingles, "No se ha podido descomprimir la versión nueva (%lu). No se ha cambiado nada. Puedes descargarla a mano desde GitHub.",
                                         "The new version could not be unzipped (%lu). Nothing has been changed. You can download it by hand from GitHub."), static_cast<unsigned long>(tar));
            return fallo(t);
        }
        // ---- cambio
        ponerFase(kSfnActInstalando, 1.0f);
        const std::string e = cambiarFicheros(ingles);
        if (!e.empty())
            return fallo(e);
        borrarDescarga();
        std::fprintf(stderr, "[sfn:actualizar] instalada\n");
        ponerFase(kSfnActInstalada, 1.0f);
    }

    void lanzar(void (*f)(bool), int fase, bool ingles)
    {
        Trabajo &t = trabajo();
        {
            std::lock_guard<std::mutex> l(t.m);
            if (trabajando(t.a.fase))
                return;
            t.a.fase = fase;
            t.a.progreso = 0.0f;
            t.a.error.clear();
        }
        if (t.hilo.joinable())
            t.hilo.join();
        t.cancelar = false;
        t.hilo = std::thread([f, ingles]
                             {
                                 try
                                 {
                                     f(ingles);
                                 }
                                 catch (const std::exception &e)
                                 {
                                     acabar(e.what()[0] ? e.what() : "error");
                                 }
                             });
    }
}

const std::string &sfnVersionActual() { return origen().version; }

void sfnActualizarBuscar(bool ingles) { lanzar(hiloBuscar, kSfnActBuscando, ingles); }

void sfnActualizarInstalar(bool ingles)
{
    if (sfnActualizarEstado().fase == kSfnActHayNueva)
        lanzar(hiloInstalar, kSfnActDescargando, ingles);
}

SfnActualizacion sfnActualizarEstado()
{
    std::lock_guard<std::mutex> l(trabajo().m);
    return trabajo().a;
}

void sfnActualizarCancelar()
{
    Trabajo &t = trabajo();
    t.cancelar = true;
    if (t.hilo.joinable())
        t.hilo.join();
}

bool sfnActualizarReiniciar()
{
    const std::wstring exe = rutaExe();
    // La version nueva espera a que se cierre esta (sfnActualizarAlArrancar): comparten game.log.
    SetEnvironmentVariableW(kVarPid, std::to_wstring(GetCurrentProcessId()).c_str());
    std::wstring cmd = L"\"" + exe + L"\"";
    cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (!ok)
    {
        std::fprintf(stderr, "[sfn:actualizar] no se pudo abrir la version nueva (%lu)\n", static_cast<unsigned long>(GetLastError()));
        return false;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void sfnActualizarAlArrancar()
{
    wchar_t b[32] = {};
    const DWORD n = GetEnvironmentVariableW(kVarPid, b, 32);
    if (n > 0 && n < 32)
    {
        SetEnvironmentVariableW(kVarPid, nullptr);
        if (HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(_wtoi(b))))
        {
            WaitForSingleObject(h, 10000);
            CloseHandle(h);
        }
    }
    // Restos de una actualizacion que no termino (update\previous se queda: es la version anterior).
    if (GetFileAttributesW(kZip) != INVALID_FILE_ATTRIBUTES || GetFileAttributesW(kNuevo) != INVALID_FILE_ATTRIBUTES)
        borrarDescarga();
}
