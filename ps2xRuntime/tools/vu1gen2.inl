// SFN (9-11): segundo traductor del VU1 (incluido desde vu1gen.cpp; semantica en src/lib/vu/ps2_vu1_rec2.h).
//
// Cada par se traduce para un estado de tiempos concreto (St): cuantos ciclos faltan para que este listo cada
// carril de cada VF, cada VI, ACC, Q, P, las banderas en cola, etc. Con ese estado la espera (stall) del par, que
// banderas/Q/P se confirman y cuando, y el estado del par siguiente se calculan aqui. Un "nodo" es (par, estado);
// si a un par se llega con estados distintos hay un nodo por estado. Los nodos se crean desde la entrada de cada
// par con todo listo (como empieza un programa) siguiendo el flujo, hasta que los estados coinciden.
//
// Ademas se siguen como constantes los VI que usan JR/JALR (direccion de subrutina y de vuelta): asi la mayoria de
// saltos dinamicos tienen destino conocido. En ejecucion se comprueba que el destino coincide.
//
// Lo que no se traduce aqui (pares reservados, saltos a destinos desconocidos con cosas pendientes, demasiados
// estados) sale al Ctx con el estado exacto (materializar2) y sigue el primer traductor.
#include "vu1_lotes_patrones.inl"

namespace gen2
{
    using vu1rec::Use;
    constexpr int32_t kDesc = INT32_MIN;
    constexpr int kMaxPorPc = 24;
    constexpr int kAnchoKvi = 6; // a partir de estos nodos en un par, se olvidan las constantes de VI

    struct FlP
    {
        uint8_t rem = 0, kind = 0, slot = 0;
        uint32_t imm = 0;
    };

    struct St
    {
        uint8_t vf[32][4]{};
        uint8_t vi[16]{};
        uint8_t acc[4]{};
        uint8_t fdiv = 0, efu[2]{0, 0}, efuRes = 0, pend = 0, bk = 0, nfl = 0;
        FlP fl[8]{};
        int32_t kvi[16];
        int32_t kbk = kDesc;
        uint8_t ctl = 0;     // 0 par normal, 1 hueco de retardo de la rama brK, 2 hueco del bit E
        uint16_t brK = 0;
        int32_t brTgt = -1;  // hueco de rama: destino (par) conocido o -1 (JR sin constante: variable jt)
        uint8_t post = 0;    // la espera del par (XGKICK) ya esta aplicada
        St()
        {
            for (auto &x : kvi)
                x = kDesc;
        }
        bool tiemposVacios() const
        {
            for (int r = 0; r < 32; ++r)
                for (int k = 0; k < 4; ++k)
                    if (vf[r][k])
                        return false;
            for (int r = 0; r < 16; ++r)
                if (vi[r])
                    return false;
            for (int k = 0; k < 4; ++k)
                if (acc[k])
                    return false;
            return fdiv == 0 && efu[0] == 0 && efu[1] == 0 && efuRes == 0 && nfl == 0 && bk == 0;
        }
        int maxRem() const
        {
            int m = std::max<int>({fdiv, efu[0], efu[1], efuRes, pend});
            for (int r = 0; r < 32; ++r)
                for (int k = 0; k < 4; ++k)
                    m = std::max<int>(m, vf[r][k]);
            for (int r = 0; r < 16; ++r)
                m = std::max<int>(m, vi[r]);
            for (int k = 0; k < 4; ++k)
                m = std::max<int>(m, acc[k]);
            for (int i = 0; i < nfl; ++i)
                m = std::max<int>(m, fl[i].rem);
            return m;
        }
        std::string tiemposKey() const
        {
            std::string s;
            s.append(reinterpret_cast<const char *>(vf), sizeof vf);
            s.append(reinterpret_cast<const char *>(vi), sizeof vi);
            s.append(reinterpret_cast<const char *>(acc), sizeof acc);
            const uint8_t b[8] = {fdiv, efu[0], efu[1], efuRes, pend, bk, nfl, 0};
            s.append(reinterpret_cast<const char *>(b), sizeof b);
            for (int i = 0; i < nfl; ++i)
            {
                const uint8_t c[3] = {fl[i].rem, fl[i].kind, fl[i].slot};
                s.append(reinterpret_cast<const char *>(c), 3);
                s.append(reinterpret_cast<const char *>(&fl[i].imm), 4);
            }
            return s;
        }
        std::string key() const
        {
            std::string s = tiemposKey();
            s.append(reinterpret_cast<const char *>(kvi), sizeof kvi);
            s.append(reinterpret_cast<const char *>(&kbk), 4);
            s.push_back(static_cast<char>(ctl));
            s.append(reinterpret_cast<const char *>(&brK), 2);
            s.append(reinterpret_cast<const char *>(&brTgt), 4);
            s.push_back(static_cast<char>(post));
            return s;
        }
    };

    std::string hx(uint32_t v)
    {
        char b[16];
        std::snprintf(b, sizeof b, "0x%Xu", v);
        return b;
    }

    struct Stats
    {
        int nodos = 0, entradas = 0, salViejo = 0, salCambio = 0, salFin = 0, jrConst = 0, jrDin = 0, jrDinAsentado = 0,
            topes = 0, divisiones = 0, ensanches = 0, lotes = 0, lotesFin = 0;
    };

    // Registros "limpios": carriles que seguro no tienen exponente 255 (los escribe la FMAC, ITOF, MAX/MIN, ABS...).
    // Para ellos normA/normAv no cambia nada y se omite. Es un analisis "en todos los caminos" sobre el grafo de nodos.
    struct Limp
    {
        uint8_t v[32]; // mascara de carriles (bit lane(c), x = 8)
        uint8_t acc;
        bool q, i;
        static Limp nada()
        {
            Limp l;
            std::memset(l.v, 0, sizeof l.v);
            l.acc = 0;
            l.q = l.i = false;
            return l;
        }
        static Limp todo()
        {
            Limp l;
            std::memset(l.v, 0xF, sizeof l.v);
            l.acc = 0xF;
            l.q = l.i = true;
            return l;
        }
        bool operator==(const Limp &o) const { return std::memcmp(v, o.v, sizeof v) == 0 && acc == o.acc && q == o.q && i == o.i; }
        void cortar(const Limp &o)
        {
            for (int r = 0; r < 32; ++r)
                v[r] &= o.v[r];
            acc &= o.acc;
            q = q && o.q;
            i = i && o.i;
        }
    };

    struct Gen
    {
        const std::vector<Pair> &P;
        const std::vector<bool> &live;
        uint32_t hash = 0;
        std::vector<St> nSt;
        std::vector<uint32_t> nK;
        std::map<std::string, int> idx;
        std::vector<int> porPc = std::vector<int>(kPairs, 0);
        std::vector<int> pendientes;
        std::map<std::string, int> estIdx;
        std::vector<St> ests;
        std::vector<int> entrada = std::vector<int>(kPairs, -1);
        uint16_t seguidos = 0; // VI seguidos como constantes (fuentes de JR/JALR)
        std::ostringstream body;
        Stats st;
        // Pasada 1: grafo (sucesores) y Q confirmada en la espera / al final de cada nodo. Pasada 2: emite con limpioIn.
        bool segunda = false;
        int cur = -1;
        std::vector<std::vector<int>> succ;
        std::vector<uint8_t> qAntes, qDespues, esEntrada;
        std::vector<Limp> limpioIn;
        bool huboQ = false;
        // SFN (20-12): lotes nativos (src/lib/vu/ps2_vu1_lotes.h). Nodo en el que empieza una vuelta -> lote, costes y destinos.
        struct LoteN
        {
            int num = 0;
            int ini[2] = {0, 0}, ciclos[2] = {0, 0}, dest[2] = {-1, -1}; // [0] camino corto, [1] con el vertice marcado
            int cFin[2] = {0, 0}, fin[2] = {-1, -1};                     // la ultima vuelta: ciclos y nodo al salir del bucle
            bool hayFin = false;
        };
        std::vector<int> costo; // ciclos de cada nodo (espera + 1)
        std::map<int, LoteN> loteNodo;
        int loteEn(uint32_t k, uint32_t &pares, uint32_t &aparte) const;
        bool loteCaminos(int id, uint32_t pares, uint32_t aparte, int ciclos[2], int dest[2], int cFin[2], int fin[2]) const;
        void buscarLotes();

        Gen(const std::vector<Pair> &p, const std::vector<bool> &l) : P(p), live(l) {}

        void reiniciar()
        {
            nSt.clear();
            nK.clear();
            idx.clear();
            porPc.assign(kPairs, 0);
            pendientes.clear();
            estIdx.clear();
            ests.clear();
            entrada.assign(kPairs, -1);
            body.str("");
            body.clear();
            st = Stats{};
            succ.clear();
            qAntes.clear();
            qDespues.clear();
            esEntrada.clear();
            costo.clear();
            cur = -1;
        }

        // Transferencia de "limpios" de un nodo (ver procesar: mismo orden que el par).
        Limp transferir(int id, Limp in) const
        {
            const uint32_t k = nK[id];
            const St &s = nSt[id];
            const Pair &p = P[k];
            if (qAntes[id])
                in.q = true;
            const vu1rec::Use uu = vu1rec::upperUse(p.upper);
            const vu1rec::Use lu = p.iBit ? vu1rec::Use{} : vu1rec::lowerUse(p.lower);
            // Nodo que solo hace la espera dinamica del XGKICK (el par lo ejecuta el nodo "tras espera").
            if (s.post == 0 && lu.pipe == vu1rec::PXgkick && !(s.ctl == 0 && (isBad(P, k) || reservado(p))))
                return in;
            Limp out = in;
            if (!p.iBit && lu.wReg != 0u && lu.wReg != uu.wReg)
            {
                const uint8_t d = lu.wLanes;
                const uint8_t opHi = static_cast<uint8_t>((p.lower >> 25) & 0x7Fu);
                const uint8_t f2 = static_cast<uint8_t>((p.lower & 3u) | ((p.lower >> 4) & 0x7Cu));
                const uint8_t src = vu1rec::cFS(p.lower);
                uint8_t m = 0;
                if (opHi == 0x40u && f2 == 0x30u) // MOVE
                    m = in.v[src];
                else if (opHi == 0x40u && f2 == 0x31u) // MR32: carril c <- carril c+1 (x=8, y=4, z=2, w=1)
                {
                    const uint8_t a = in.v[src];
                    m = static_cast<uint8_t>(((a & 4u) ? 8u : 0u) | ((a & 2u) ? 4u : 0u) | ((a & 1u) ? 2u : 0u) | ((a & 8u) ? 1u : 0u));
                }
                else if (opHi == 0x40u && (f2 == 0x40u || f2 == 0x41u)) // RNEXT / RGET: exponente 127
                    m = 0xF;
                out.v[lu.wReg] = static_cast<uint8_t>((out.v[lu.wReg] & ~d) | (m & d));
            }
            if (uu.wReg != 0u || uu.accWrite != 0u)
            {
                const uint8_t op = static_cast<uint8_t>(p.upper & 0x3Fu);
                const uint8_t sp = op >= 0x3Cu ? vu1rec::upperSpecial(p.upper) : 0xFFu;
                const bool ftoi = sp >= 0x14u && sp <= 0x17u;
                const uint8_t d = vu1rec::cDEST(p.upper);
                if (uu.wReg != 0u)
                    out.v[uu.wReg] = static_cast<uint8_t>(ftoi ? (out.v[uu.wReg] & ~d) : (out.v[uu.wReg] | d));
                if (uu.accWrite != 0u)
                    out.acc = static_cast<uint8_t>(out.acc | d);
            }
            if (p.iBit)
                out.i = true;
            if (qDespues[id])
                out.q = true;
            out.v[0] = 0xF; // VF0 = (0,0,0,1) (runRecompiled lo comprueba antes de usar este traductor)
            return out;
        }

        void limpios()
        {
            const size_t n = nSt.size();
            std::vector<std::vector<int>> pred(n);
            for (size_t a = 0; a < n; ++a)
                for (int b : succ[a])
                    pred[b].push_back(static_cast<int>(a));
            limpioIn.assign(n, Limp::todo());
            Limp entradaL = Limp::nada();
            entradaL.v[0] = 0xF;
            std::vector<Limp> out(n, Limp::todo());
            std::vector<char> enCola(n, 1);
            std::vector<int> cola;
            for (size_t a = 0; a < n; ++a)
                cola.push_back(static_cast<int>(a));
            while (!cola.empty())
            {
                const int a = cola.back();
                cola.pop_back();
                enCola[a] = 0;
                Limp in = Limp::todo();
                if (esEntrada[a])
                    in = entradaL;
                for (int pr : pred[a])
                    in.cortar(out[pr]);
                limpioIn[a] = in;
                const Limp o = transferir(a, in);
                if (!(o == out[a]))
                {
                    out[a] = o;
                    for (int b : succ[a])
                        if (!enCola[b])
                        {
                            enCola[b] = 1;
                            cola.push_back(b);
                        }
                }
            }
        }

        int estado(const St &s)
        {
            St t = s;
            // la tabla de salida solo necesita los tiempos
            const std::string k = t.tiemposKey();
            auto it = estIdx.find(k);
            if (it != estIdx.end())
                return it->second;
            const int i = static_cast<int>(ests.size());
            ests.push_back(t);
            estIdx.emplace(k, i);
            return i;
        }

        std::string salida(int kind, const std::string &pcExpr, const St &s)
        {
            if (kind == 1)
                ++st.salCambio;
            else
                ++st.salFin;
            std::ostringstream o;
            o << "{ exEst = " << estado(s) << "; exPc = " << pcExpr << "; exKind = " << kind << "; goto salir; }";
            return o.str();
        }

        int nodo(uint32_t k, St s)
        {
            k %= kPairs;
            if (porPc[k] >= kAnchoKvi)
            {
                bool habia = false;
                for (auto &x : s.kvi)
                    if (x != kDesc)
                        habia = true;
                if (s.kbk != kDesc)
                    habia = true;
                for (auto &x : s.kvi)
                    x = kDesc;
                s.kbk = kDesc;
                if (habia)
                    ++st.ensanches;
            }
            const std::string key = std::to_string(k) + ":" + s.key();
            auto it = idx.find(key);
            if (it != idx.end())
                return it->second;
            if (porPc[k] >= kMaxPorPc)
            {
                ++st.topes;
                return -1;
            }
            const int id = static_cast<int>(nSt.size());
            nSt.push_back(s);
            nK.push_back(k);
            idx.emplace(key, id);
            succ.emplace_back();
            qAntes.push_back(0);
            qDespues.push_back(0);
            esEntrada.push_back(0);
            costo.push_back(1);
            ++porPc[k];
            pendientes.push_back(id);
            return id;
        }

        // Paso a otro nodo: si solo queda pend, se pasa a pmax (dinamico) para que los estados coincidan.
        std::string ir(uint32_t k, St s, bool porSalto)
        {
            std::ostringstream o;
            if (s.ctl == 0 && s.post == 0 && s.pend != 0 && s.tiemposVacios())
            {
                o << "if (cyc + " << int(s.pend) << "u > pmax) pmax = cyc + " << int(s.pend) << "u; ";
                s.pend = 0;
            }
            const int id = nodo(k, s);
            if (id < 0)
            {
                ++st.salViejo;
                o << salida(1, hx(pcOf(k)), s);
            }
            else
            {
                o << "goto N" << id << ";";
                if (cur >= 0)
                    succ[cur].push_back(id);
            }
            (void)porSalto;
            return o.str();
        }

        // Avanza n ciclos: resta n a todo y confirma (en el orden del interprete) lo que llega a 0.
        void avanzar(St &s, int n, std::ostream &o)
        {
            if (n <= 0)
                return;
            struct Ev
            {
                int rem, tipo, i;
            };
            std::vector<Ev> ev;
            for (int i = 0; i < s.nfl; ++i)
                if (s.fl[i].rem <= n)
                    ev.push_back({s.fl[i].rem, 0, i});
            if (s.fdiv != 0 && s.fdiv <= n)
                ev.push_back({s.fdiv, 1, 0});
            for (int k = 0; k < 2; ++k)
                if (s.efu[k] != 0 && s.efu[k] <= n)
                    ev.push_back({s.efu[k], 2, k});
            std::stable_sort(ev.begin(), ev.end(), [](const Ev &a, const Ev &b) { return a.rem != b.rem ? a.rem < b.rem : a.tipo < b.tipo; });
            for (const Ev &e : ev)
            {
                if (e.tipo == 0)
                {
                    const FlP &f = s.fl[e.i];
                    if (f.kind == 0)
                        o << "    R.mac = fq" << int(f.slot) << " & 0xFFFFu; { const uint32_t c_ = fq" << int(f.slot)
                          << " >> 16; R.status = (R.status & 0xFF0u) | c_ | (c_ << 6); }\n";
                    else if (f.kind == 1)
                        o << "    R.mac = fq" << int(f.slot) << " & 0xFFFFu;\n";
                    else if (f.kind == 2)
                        o << "    R.clip = " << hx(f.imm) << ";\n";
                    else
                        o << "    R.status = (R.status & 0x03Fu) | " << hx(f.imm & 0xFC0u) << ";\n";
                }
                else if (e.tipo == 1)
                {
                    huboQ = true;
                    o << "    R.q = qPend; R.status = (R.status & 0xFCFu) | diPend | (diPend << 6);\n";
                }
                else
                    o << "    R.p = pP" << e.i << ";\n";
            }
            auto dec = [n](uint8_t &x) { x = static_cast<uint8_t>(x > n ? x - n : 0); };
            for (auto &r : s.vf)
                for (auto &x : r)
                    dec(x);
            for (auto &x : s.vi)
                dec(x);
            for (auto &x : s.acc)
                dec(x);
            dec(s.fdiv);
            dec(s.efu[0]);
            dec(s.efu[1]);
            dec(s.efuRes);
            dec(s.pend);
            int m = 0;
            for (int i = 0; i < s.nfl; ++i)
            {
                FlP f = s.fl[i];
                if (f.rem <= n)
                    continue;
                f.rem = static_cast<uint8_t>(f.rem - n);
                s.fl[m++] = f;
            }
            for (int i = m; i < 8; ++i)
                s.fl[i] = FlP{};
            s.nfl = static_cast<uint8_t>(m);
        }

        static bool reservado(const Pair &p)
        {
            const Use uu = vu1rec::upperUse(p.upper);
            const Use lu = p.iBit ? Use{} : vu1rec::lowerUse(p.lower);
            return uu.reserved || lu.reserved;
        }

        bool esEfu(const Pair &p) const
        {
            if (p.iBit)
                return false;
            const Use lu = vu1rec::lowerUse(p.lower);
            return lu.pipe == vu1rec::PEfu && !lu.waitP;
        }

        // Constante de un VI (solo los seguidos; VI0 = 0).
        int32_t kv(const St &s, uint8_t r) const
        {
            if (r == 0)
                return 0;
            return (seguidos & (1u << r)) ? s.kvi[r] : kDesc;
        }

        // Nuevo valor constante (o kDesc) del VI que escribe la lower L.
        int32_t viConst(const St &s, uint32_t L, uint32_t pc, uint8_t reg) const
        {
            const uint8_t opHi = static_cast<uint8_t>((L >> 25) & 0x7Fu);
            const uint8_t viT = vu1rec::cVIT(L), viS = vu1rec::cVIS(L), viD = vu1rec::cVID(L);
            auto i16 = [](int32_t v) { return static_cast<int32_t>(static_cast<int16_t>(v)); };
            if (opHi == 0x08u || opHi == 0x09u)
            {
                const int16_t imm = static_cast<int16_t>(static_cast<int16_t>(L & 0x7FFu) | ((L >> 10) & 0x7800u));
                const int32_t a = kv(s, viS);
                if (a == kDesc || reg != viT)
                    return kDesc;
                return opHi == 0x08u ? i16(a + imm) : i16(a - imm);
            }
            if (opHi == 0x21u || opHi == 0x25u)
                return reg == viT ? static_cast<int32_t>((pc + 16u) / 8u) : kDesc;
            if (opHi == 0x40u)
            {
                const uint8_t funct = static_cast<uint8_t>(L & 0x3Fu);
                const int32_t a = kv(s, viS), b = kv(s, viT);
                if (funct == 0x30u || funct == 0x31u || funct == 0x34u || funct == 0x35u)
                {
                    if (a == kDesc || b == kDesc || reg != viD)
                        return kDesc;
                    if (funct == 0x30u) return i16(a + b);
                    if (funct == 0x31u) return i16(a - b);
                    if (funct == 0x34u) return i16(a & b);
                    return i16(a | b);
                }
                if (funct == 0x32u)
                {
                    const int16_t imm5 = static_cast<int16_t>(static_cast<int32_t>(((L >> 6) & 0x1Fu) << 27) >> 27);
                    if (a == kDesc || reg != viT)
                        return kDesc;
                    return i16(a + imm5);
                }
                if (funct >= 0x3Cu)
                {
                    const uint8_t f2 = static_cast<uint8_t>((L & 3u) | ((L >> 4) & 0x7Cu));
                    if ((f2 == 0x34u || f2 == 0x36u) && reg == viS && a != kDesc)
                        return i16(f2 == 0x34u ? a + 1 : a - 1);
                    if ((f2 == 0x35u || f2 == 0x37u) && reg == viT && b != kDesc)
                        return i16(f2 == 0x35u ? b + 1 : b - 1);
                }
            }
            return kDesc;
        }

        void procesar(int id);
        bool generar(const std::string &path);
    };

    void Gen::procesar(int id)
    {
        const uint32_t k = nK[id];
        St s = nSt[id];
        cur = id;
        huboQ = false;
        const Pair &p = P[k];
        const uint32_t pc = pcOf(k);
        const uint32_t k1 = (k + 1u) % kPairs;
        std::ostringstream &o = body;
        o << "N" << id << ": // pc " << hx(pc) << (s.ctl == 1 ? " (hueco de rama)" : s.ctl == 2 ? " (hueco de E)" : "") << (s.post ? " (tras espera)" : "") << "\n";
        if (s.ctl == 0 && s.post == 0)
        {
            // Sin comprobacion ok[] por par: runRecompiled solo usa este traductor si la memoria de codigo es identica
            // a la imagen (todos los pares coinciden).
            if (isBad(P, k))
            {
                o << "    " << salida(1, hx(pc), s) << "\n";
                return;
            }
            const bool grupo = (p.branch || p.eBit) && !p.reserved;
            if (reservado(p) || (grupo && reservado(P[k1])) || (p.dtBit && (p.branch || p.eBit)))
            {
                ++st.salViejo;
                o << "    " << salida(1, hx(pc), s) << "\n";
                return;
            }
        }
        if (segunda && loteNodo.count(id))
        {
            const LoteN &l = loteNodo[id];
            const int mayor = std::max({l.ciclos[0], l.ciclos[1], l.ini[0], l.ini[1], l.cFin[0], l.cFin[1]});
            // Sin salida directa (hayFin) se deja siempre la ultima vuelta al codigo traducido: tope = vueltas que faltan - 1.
            o << "    if (g_vuLotes && R.vi[2] > 1 && cyc <= limit)\n    {\n        uint64_t adc_ = 0, tope_ = (limit - cyc) / " << mayor << "u;\n";
            if (!l.hayFin)
                o << "        if (tope_ >= static_cast<uint64_t>(R.vi[2])) tope_ = static_cast<uint64_t>(R.vi[2]) - 1u;\n";
            o << "        bool fin_ = false;\n        uint32_t fq_[2];\n        const uint32_t n_ = lote<" << l.num << ">(R, c, mem, cyc, tope_, adc_, fin_, fq_);\n        if (n_ != 0u)\n        {\n            cyc += "
              << l.ciclos[0] << "u * n_ + " << l.ciclos[1] - l.ciclos[0] << " * std::popcount(adc_)";
            if (l.ini[0] != l.ciclos[0] || l.ini[1] != l.ciclos[1])
                o << " + ((adc_ & 1u) != 0u ? " << l.ini[1] - l.ciclos[1] << " : " << l.ini[0] - l.ciclos[0] << ")";
            o << ";\n            const bool marca_ = ((adc_ >> (n_ - 1u)) & 1u) != 0u;\n";
            if (l.hayFin)
            {
                o << "            if (fin_)\n            {\n";
                if (l.cFin[0] != l.ciclos[0] || l.cFin[1] != l.ciclos[1])
                    o << "                cyc += marca_ ? " << l.cFin[1] - l.ciclos[1] << " : " << l.cFin[0] - l.ciclos[0] << ";\n";
                for (int i = 0; i < nSt[l.fin[0]].nfl; ++i)
                    o << "                fq" << int(nSt[l.fin[0]].fl[i].slot) << " = fq_[" << i << "];\n";
                if (l.fin[0] != l.fin[1])
                    o << "                if (marca_) goto N" << l.fin[1] << ";\n";
                o << "                goto N" << l.fin[0] << ";\n            }\n";
            }
            if (l.dest[0] != l.dest[1])
                o << "            if (marca_) goto N" << l.dest[1] << ";\n";
            o << "            (void)marca_;\n            goto N" << l.dest[0] << ";\n        }\n    }\n";
            ++st.lotes;
            st.lotesFin += l.hayFin ? 1 : 0;
        }
        const Use uu = vu1rec::upperUse(p.upper);
        const Use lu = p.iBit ? Use{} : vu1rec::lowerUse(p.lower);

        // ---- espera (calculatePairReadyCycle) ----
        if (s.post == 0)
        {
            int S = 0;
            auto waitVf = [&](const Use &u)
            {
                for (uint32_t i = 0; i < u.rCount; ++i)
                    for (uint32_t c = 0; c < 4u; ++c)
                        if ((u.rLanes[i] & vu1rec::lane(c)) != 0u)
                            S = std::max<int>(S, s.vf[u.rReg[i]][c]);
            };
            waitVf(uu);
            waitVf(lu);
            const uint16_t viR = uu.viRead | lu.viRead;
            for (int r = 1; r < 16; ++r)
                if (viR & (1u << r))
                    S = std::max<int>(S, s.vi[r]);
            const uint8_t accR = uu.accRead | lu.accRead;
            for (int c = 0; c < 4; ++c)
                if (accR & vu1rec::lane(c))
                    S = std::max<int>(S, s.acc[c]);
            if (lu.pipe == vu1rec::PFdiv || lu.waitQ)
                S = std::max<int>(S, s.fdiv);
            if (lu.pipe == vu1rec::PEfu && !lu.waitP)
                S = std::max<int>(S, s.efuRes);
            if (lu.waitP)
                S = std::max<int>({S, int(s.efu[0]), int(s.efu[1])});
            costo[id] = S + 1;
            if (S > 0)
            {
                o << "    cyc += " << S << "u;\n";
                avanzar(s, S, o);
            }
            qAntes[id] = huboQ ? 1 : 0;
            if (lu.pipe == vu1rec::PXgkick)
            {
                // Espera dinamica: termina el XGKICK anterior. Cada retraso posible da un estado distinto.
                ++st.divisiones;
                o << "    { uint64_t d_ = 0; if (c.xgA) { c.s->pc = " << hx(pc) << "; xgFinishAll(c); if (c.xgLast > cyc) d_ = c.xgLast - cyc; } cyc += d_;\n";
                const int M = s.maxRem();
                if (M == 0)
                {
                    St t = s;
                    t.post = 1;
                    o << "      " << ir(k, t, false) << " }\n";
                    return;
                }
                o << "      switch (d_ < " << M << "u ? static_cast<int>(d_) : " << M << ")\n      {\n";
                for (int d = 0; d <= M; ++d)
                {
                    St t = s;
                    std::ostringstream cm;
                    avanzar(t, d, cm);
                    t.post = 1;
                    o << "      case " << d << ":\n" << cm.str() << "        " << ir(k, t, false) << "\n";
                }
                o << "      default: __assume(0);\n      }\n    }\n";
                return;
            }
        }

        // ---- el par ----
        const bool live = this->live[k];
        const bool pushFl = writesFlags(p) && live;
        const uint8_t viW = vu1rec::firstVi(lu.viWrite);
        const bool ponBk = viW != 0u && lu.delaysBranch;
        const uint8_t opHi = static_cast<uint8_t>((p.lower >> 25) & 0x7Fu);
        const uint8_t f2 = static_cast<uint8_t>((p.lower & 3u) | ((p.lower >> 4) & 0x7Cu));
        const bool esLow40 = !p.iBit && opHi == 0x40u && (p.lower & 0x3Fu) >= 0x3Cu;
        const bool esDiv = esLow40 && (f2 == 0x38u || f2 == 0x39u || f2 == 0x3Au);
        const bool esEfuOp = esEfu(p);
        const bool esStore = !p.iBit && (opHi == 0x01u || opHi == 0x05u || (esLow40 && (f2 == 0x35u || f2 == 0x37u || f2 == 0x3Fu)));
        const uint8_t uop = static_cast<uint8_t>(p.upper & 0x3Fu);
        const bool esClip = uop >= 0x3Cu && vu1rec::upperSpecial(p.upper) == 0x1Fu;
        const bool hayUpper = uu.wReg != 0u || uu.accWrite != 0u || pushFl || esClip;
        o << "    {\n";
        if (hayUpper)
        {
            // Operandos que no hace falta normalizar (limpios en los carriles que se usan).
            Limp L = segunda ? limpioIn[id] : Limp::nada();
            if (qAntes[id])
                L.q = true;
            const uint8_t dest = vu1rec::cDEST(p.upper), fs = vu1rec::cFS(p.upper), ft = vu1rec::cFT(p.upper);
            const uint8_t sel = uop < 0x3Cu ? uop : vu1rec::upperSpecial(p.upper);
            int lm = 0;
            if ((L.v[fs] & dest) == dest)
                lm |= 1;
            if (sel <= 0x0Fu || (sel >= 0x18u && sel <= 0x1Bu))
            {
                if (L.v[ft] & vu1rec::lane(sel & 3u))
                    lm |= 2;
            }
            else if (sel == 0x28u || sel == 0x29u || sel == 0x2Au || sel == 0x2Cu || sel == 0x2Du)
            {
                if ((L.v[ft] & dest) == dest)
                    lm |= 2;
            }
            if ((L.acc & dest) == dest)
                lm |= 4;
            const bool useQ = sel == 0x1Cu || sel == 0x20u || sel == 0x21u || sel == 0x24u || sel == 0x25u;
            if (useQ ? L.q : L.i)
                lm |= 8;
            o << "      uint32_t fl_ = 0; const __m128 u_ = up2<" << hx(p.upper) << ", " << (live ? "true" : "false") << ", " << lm
              << ">(R, fl_); (void)fl_; (void)u_;\n";
        }
        if (p.iBit)
        {
            float imm;
            std::memcpy(&imm, &p.lower, 4);
            o << "      { uint32_t b_ = " << hx(p.lower) << "; float f_; std::memcpy(&f_, &b_, 4); R.i = norm(f_); }\n";
        }
        else if (!(p.lower == 0u || p.lower == 0x8000033Cu))
        {
            if (ponBk)
                o << "      const int32_t bkN_ = R.vi[" << int(viW) << "];\n";
            o << "      LowOut2 lo_; lo2<" << hx(p.lower) << ", " << hx(pc) << ", " << int(uu.wReg) << ", " << int(s.bk) << ">(R, c, mem, cyc, bkVal, lo_); (void)lo_;\n";
            if (ponBk)
                o << "      bkVal = bkN_;\n";
        }
        if (uu.wReg != 0u)
            o << "      R.v[" << int(uu.wReg) << "] = blendDest<" << int(vu1rec::cDEST(p.upper)) << ">(R.v[" << int(uu.wReg) << "], u_);\n";
        if (uu.accWrite != 0u)
            o << "      R.acc = blendDest<" << int(vu1rec::cDEST(p.upper)) << ">(R.acc, u_);\n";

        // banderas de la upper (cola)
        if (pushFl)
        {
            uint8_t usados = 0;
            for (int i = 0; i < s.nfl; ++i)
                if (s.fl[i].kind <= 1)
                    usados |= static_cast<uint8_t>(1u << s.fl[i].slot);
            int slot = 0;
            while (slot < 4 && (usados & (1u << slot)))
                ++slot;
            if (slot >= 4 || s.nfl >= 8)
            {
                std::fprintf(stderr, "vu1gen2: cola de banderas llena en pc 0x%x\n", pc);
                std::exit(3);
            }
            o << "      fq" << slot << " = fl_;\n";
            s.fl[s.nfl++] = FlP{4, 0, static_cast<uint8_t>(slot), 0u};
            s.pend = std::max<uint8_t>(s.pend, 4);
        }
        // lower: colas y marcas
        if (!p.iBit)
        {
            if (opHi == 0x11u) // FCSET
            {
                s.fl[s.nfl++] = FlP{4, 2, 0, p.lower & 0xFFFFFFu};
                s.pend = std::max<uint8_t>(s.pend, 4);
            }
            else if (opHi == 0x15u) // FSSET: las entradas de este ciclo dejan de escribir STATUS
            {
                for (int i = 0; i < s.nfl; ++i)
                    if (s.fl[i].rem == 4 && s.fl[i].kind == 0)
                        s.fl[i].kind = 1;
                const uint16_t imm12 = static_cast<uint16_t>((((p.lower >> 21) & 1u) << 11) | (p.lower & 0x7FFu));
                s.fl[s.nfl++] = FlP{4, 3, 0, static_cast<uint32_t>(imm12) & 0xFC0u};
                s.pend = std::max<uint8_t>(s.pend, 4);
            }
            if (esStore)
                s.pend = std::max<uint8_t>(s.pend, 1);
            if (esDiv)
            {
                o << "      qPend = lo_.qv; diPend = lo_.di;\n";
                s.fdiv = lu.latency;
                s.pend = std::max<uint8_t>(s.pend, lu.latency);
            }
            if (esEfuOp)
            {
                int slot = s.efu[0] == 0 ? 0 : s.efu[1] == 0 ? 1 : -1;
                if (slot < 0)
                {
                    std::fprintf(stderr, "vu1gen2: EFU ocupada en pc 0x%x\n", pc);
                    std::exit(3);
                }
                o << "      pP" << slot << " = lo_.pv;\n";
                s.efu[slot] = lu.latency;
                s.efuRes = static_cast<uint8_t>(lu.latency > 0 ? lu.latency - 1 : 0);
                s.pend = std::max<uint8_t>(s.pend, lu.latency);
            }
        }
        // markPairWrites
        if (lu.wReg != 0u && lu.wReg != uu.wReg)
        {
            const uint8_t lat = lu.vfLatency != 0u ? lu.vfLatency : lu.latency;
            for (int c = 0; c < 4; ++c)
                if (lu.wLanes & vu1rec::lane(c))
                    s.vf[lu.wReg][c] = lat;
            s.pend = std::max<uint8_t>(s.pend, lat);
        }
        if (uu.wReg != 0u)
        {
            for (int c = 0; c < 4; ++c)
                if (uu.wLanes & vu1rec::lane(c))
                    s.vf[uu.wReg][c] = 4;
            s.pend = std::max<uint8_t>(s.pend, 4);
        }
        // constantes de VI (antes de marcar viW)
        const int32_t kbkNuevo = ponBk ? kv(s, viW) : kDesc;
        int32_t kNuevo = kDesc;
        if (viW != 0u && (seguidos & (1u << viW)))
            kNuevo = viConst(s, p.lower, pc, viW);
        // el destino de la rama se calcula con los VI de antes del par
        int32_t tgtConst = -1;
        if (p.branch)
        {
            if (!p.dynBranch)
                tgtConst = static_cast<int32_t>(targetOf(p, k));
            else
            {
                const uint8_t viS = vu1rec::cVIS(p.lower);
                int32_t v = (viS != 0u && s.bk == viS) ? ((seguidos & (1u << viS)) ? s.kbk : kDesc) : kv(s, viS);
                if (v != kDesc)
                    tgtConst = static_cast<int32_t>(((static_cast<uint32_t>(static_cast<uint16_t>(v)) * 8u) & 0x3FFFu) / 8u);
            }
        }
        if (viW != 0u)
        {
            const uint8_t lat = lu.viLatency != 0u ? lu.viLatency : lu.latency;
            s.vi[viW] = lat;
            s.pend = std::max<uint8_t>(s.pend, lat);
            if (seguidos & (1u << viW))
                s.kvi[viW] = kNuevo;
        }
        // otros VI escritos (no deberia haber) pierden su constante
        for (int r = 1; r < 16; ++r)
            if ((lu.viWrite & (1u << r)) && r != viW)
                s.kvi[r] = kDesc;
        if (uu.accWrite != 0u)
        {
            for (int c = 0; c < 4; ++c)
                if (uu.accWrite & vu1rec::lane(c))
                    s.acc[c] = 1;
            s.pend = std::max<uint8_t>(s.pend, 1);
        }
        s.bk = ponBk ? viW : 0u;
        s.kbk = ponBk ? kbkNuevo : kDesc;
        if (p.branch && s.ctl == 0)
        {
            if (!p.uncond)
                o << "      tk = lo_.taken;\n";
            if (p.dynBranch)
                o << "      jt = lo_.tgt;\n";
        }
        o << "    }\n    cyc += 1u;\n";
        huboQ = false;
        avanzar(s, 1, o);
        qDespues[id] = huboQ ? 1 : 0;
        const uint8_t ctl = s.ctl;
        const uint16_t brK = s.brK;
        const int32_t brTgt = s.brTgt;
        s.post = 0;
        s.ctl = 0;
        s.brK = 0;
        s.brTgt = -1;

        // ---- flujo ----
        if (ctl == 1)
        {
            const Pair &b = P[brK];
            const uint32_t k2 = (brK + 2u) % kPairs;
            if (b.eBit)
            {
                std::string tgtExpr = b.dynBranch ? (brTgt >= 0 ? hx(pcOf(brTgt)) : std::string("jt")) : hx(pcOf(targetOf(b, brK)));
                if (b.uncond)
                    o << "    " << salida(0, tgtExpr, s) << "\n";
                else
                    o << "    " << salida(0, "(tk ? " + tgtExpr + " : " + hx(pcOf(k2)) + ")", s) << "\n";
                return;
            }
            if (b.dynBranch && brTgt < 0)
            {
                ++st.jrDin;
                o << "    if (cyc > limit) { budget(c, jt); " << salida(2, "0u", s) << " }\n";
                if (s.tiemposVacios())
                {
                    ++st.jrDinAsentado;
                    if (s.pend)
                        o << "    if (cyc + " << int(s.pend) << "u > pmax) pmax = cyc + " << int(s.pend) << "u;\n";
                    o << "    pc = jt; goto dispatch;\n";
                }
                else
                    o << "    " << salida(1, "jt", s) << "\n";
                return;
            }
            if (b.dynBranch)
            {
                ++st.jrConst;
                o << "    if (jt != " << hx(pcOf(brTgt)) << ") " << salida(1, "jt", s) << "\n";
                o << "    if (cyc > limit) { budget(c, " << hx(pcOf(brTgt)) << "); " << salida(2, "0u", s) << " }\n";
                o << "    " << ir(brTgt, s, true) << "\n";
                return;
            }
            const uint32_t tgt = targetOf(b, brK);
            if (b.uncond)
            {
                o << "    if (cyc > limit) { budget(c, " << hx(pcOf(tgt)) << "); " << salida(2, "0u", s) << " }\n";
                o << "    " << ir(tgt, s, true) << "\n";
            }
            else
            {
                o << "    if (tk)\n    {\n        if (cyc > limit) { budget(c, " << hx(pcOf(tgt)) << "); " << salida(2, "0u", s) << " }\n";
                o << "        " << ir(tgt, s, true) << "\n    }\n";
                o << "    " << ir(k2, s, false) << "\n";
            }
            return;
        }
        if (ctl == 2)
        {
            o << "    " << salida(0, hx(pcOf((k + 1u) % kPairs)), s) << "\n";
            return;
        }
        if (p.dtBit)
        {
            const bool d = (p.upper & 0x10000000u) != 0u, tb = (p.upper & 0x08000000u) != 0u;
            const std::string dc = d ? "c.s->dBitEnabled" : "false", tc = tb ? "c.s->tBitEnabled" : "false";
            o << "    if (" << dc << " || " << tc << ")\n    {\n        c.s->stoppedByD = " << dc << ";\n        c.s->stoppedByT = " << tc
              << ";\n        " << salida(0, hx(pcOf(k1)), s) << "\n    }\n";
        }
        if (p.branch)
        {
            s.ctl = 1;
            s.brK = static_cast<uint16_t>(k);
            s.brTgt = tgtConst;
            o << "    " << ir(k1, s, false) << "\n";
            return;
        }
        if (p.eBit)
        {
            s.ctl = 2;
            o << "    " << ir(k1, s, false) << "\n";
            return;
        }
        o << "    " << ir(k1, s, false) << "\n";
    }

    // Numero del lote cuyo bucle empieza en k (0 = ninguno). El camino del vertice marcado sale del bucle, hace
    // "ior vi14, vi13, vi14 / b / isw.w vi14, 2(vi4)" en otro sitio (aparte) y vuelve: tambien se comprueba.
    int Gen::loteEn(uint32_t k, uint32_t &pares, uint32_t &aparte) const
    {
        for (const auto &l : kLotes)
        {
            if (k + l.pares > kPairs)
                continue;
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t j = 0; j < l.pares; ++j)
                for (const uint32_t x : {P[k + j].lower, P[k + j].upper})
                    for (int b = 0; b < 32; b += 8)
                        h = (h ^ ((x >> b) & 0xFFu)) * 0x100000001b3ull;
            if (h != l.huella)
                continue;
            const uint32_t t = targetOf(P[k + l.salto], k + l.salto);
            if (t + 3u > kPairs || P[t].lower != l.ior || P[t].upper != l.nop || !P[t + 1u].branch || (P[t + 1u].lower >> 25) != 0x20u ||
                P[t + 1u].upper != l.nop || targetOf(P[t + 1u], t + 1u) != k + l.vuelta || P[t + 2u].lower != l.isw || P[t + 2u].upper != l.nop)
                continue;
            pares = l.pares;
            aparte = t;
            return l.num;
        }
        return 0;
    }
    // Los dos caminos de una vuelta desde el nodo id: ciclos y nodo al que llegan. false si alguno depende de algo mas.
    bool Gen::loteCaminos(int id, uint32_t pares, uint32_t aparte, int ciclos[2], int dest[2], int cFin[2], int fin[2]) const
    {
        const uint32_t k0 = nK[id];
        dest[0] = dest[1] = fin[0] = fin[1] = -1;
        bool bien = true;
        std::vector<std::tuple<int, int, int, int>> pila{{id, 0, 0, 0}}; // nodo, ciclos, pares, camino
        while (!pila.empty() && bien)
        {
            auto [n, c, np, cam] = pila.back();
            pila.pop_back();
            c += costo[n];
            if (++np > 200)
                return false;
            for (const int x : succ[n])
            {
                const uint32_t kx = nK[x];
                if (kx == k0)
                {
                    if (nSt[x].ctl != 0 || nSt[x].post != 0 || (dest[cam] >= 0 && (dest[cam] != x || ciclos[cam] != c)))
                        bien = false;
                    dest[cam] = x;
                    ciclos[cam] = c;
                }
                else if (kx == k0 + pares)
                {
                    if (nSt[x].ctl != 0 || nSt[x].post != 0 || (fin[cam] >= 0 && (fin[cam] != x || cFin[cam] != c)))
                        bien = false;
                    fin[cam] = x;
                    cFin[cam] = c;
                }
                else if ((kx > k0 && kx < k0 + pares) || (kx >= aparte && kx < aparte + 3u))
                    pila.emplace_back(x, c, np, cam | (kx == aparte ? 1 : 0));
            }
        }
        return bien && dest[0] >= 0 && dest[1] >= 0;
    }
    void Gen::buscarLotes()
    {
        loteNodo.clear();
        for (size_t i = 0; i < nSt.size(); ++i)
        {
            uint32_t pares = 0, aparte = 0;
            const int id = static_cast<int>(i), num = nSt[i].ctl == 0 && nSt[i].post == 0 ? loteEn(nK[i], pares, aparte) : 0;
            if (num == 0)
                continue;
            LoteN l;
            l.num = num;
            int cf0[2], f0[2];
            bool bien = loteCaminos(id, pares, aparte, l.ini, l.dest, cf0, f0);
            for (int a = 0; a < 2 && bien; ++a)
            {
                // El nodo al que se llega tiene que repetir: mismos destinos y mismos ciclos, sin divisiones a medias.
                int c[2] = {0, 0}, d[2] = {-1, -1};
                const St &s = nSt[l.dest[a]];
                int cf[2] = {0, 0}, f[2] = {-1, -1};
                bien = loteCaminos(l.dest[a], pares, aparte, c, d, cf, f) && d[0] == l.dest[0] && d[1] == l.dest[1] && s.fdiv == 0 &&
                       s.efu[0] == 0 && s.efu[1] == 0;
                for (int i = 0; i < s.nfl; ++i)
                    bien = bien && s.fl[i].kind <= 1; // solo MAC/STATUS de la vuelta anterior: se pisan antes de leerse
                if (a == 1 && (c[0] != l.ciclos[0] || c[1] != l.ciclos[1]))
                    bien = false;
                // Salida del bucle: sin nada a medias salvo las dos banderas del lote 2 (las da la funcion).
                bool sirve = f[0] >= 0 && f[1] >= 0 && (a == 0 || (l.hayFin && f[0] == l.fin[0] && f[1] == l.fin[1] && cf[0] == l.cFin[0] && cf[1] == l.cFin[1]));
                for (int e = 0; e < 2 && sirve; ++e)
                {
                    const St &t = nSt[f[e]];
                    sirve = t.fdiv == 0 && t.efu[0] == 0 && t.efu[1] == 0 && t.nfl == (num == 2 ? 2 : 0);
                    for (int i = 0; i < t.nfl; ++i)
                        sirve = sirve && t.fl[i].kind <= 1 && t.fl[i].slot == nSt[f[0]].fl[i].slot;
                }
                l.hayFin = sirve;
                for (int e = 0; e < 2; ++e)
                {
                    l.ciclos[e] = c[e];
                    l.fin[e] = f[e];
                    l.cFin[e] = cf[e];
                }
            }
            if (bien)
                loteNodo[id] = l;
            else
                std::printf("  lote %d en 0x%x: tiempos no estables, no se pone (nodo %d: %d y %d ciclos, a %d y %d; fdiv %d banderas %d)\n", num, pcOf(nK[i]), id, l.ini[0], l.ini[1], l.dest[0], l.dest[1], l.dest[0] >= 0 ? nSt[l.dest[0]].fdiv : -1, l.dest[0] >= 0 ? nSt[l.dest[0]].nfl : -1);
        }
    }

    bool Gen::generar(const std::string &path)
    {
        // VI seguidos como constantes: los que leen JR/JALR
        for (uint32_t k = 0; k < kPairs; ++k)
            if (P[k].dynBranch && !P[k].iBit)
            {
                const uint8_t viS = vu1rec::cVIS(P[k].lower);
                if (viS != 0u)
                    seguidos = static_cast<uint16_t>(seguidos | (1u << viS));
            }
        // Dos pasadas iguales (los nodos salen con los mismos numeros): la primera da el grafo para el analisis de
        // registros limpios, la segunda emite el codigo con ese resultado.
        size_t nodos1 = 0;
        for (int pasada = 0; pasada < 2; ++pasada)
        {
            reiniciar();
            segunda = pasada == 1;
            estado(St{}); // 0 = todo listo
            for (uint32_t k = 0; k < kPairs; ++k)
            {
                entrada[k] = nodo(k, St{});
                esEntrada[entrada[k]] = 1;
            }
            st.entradas = static_cast<int>(kPairs);
            for (size_t q = 0; q < pendientes.size(); ++q)
                procesar(pendientes[q]);
            st.nodos = static_cast<int>(nSt.size());
            if (pasada == 0)
            {
                nodos1 = nSt.size();
                limpios();
                buscarLotes();
            }
            else if (nSt.size() != nodos1)
            {
                std::fprintf(stderr, "vu1gen2: las dos pasadas no coinciden (%zu / %zu nodos)\n", nodos1, nSt.size());
                std::exit(3);
            }
        }

        std::ostringstream o;
        o << "// Generado por tools/vu1gen (segundo traductor) a partir de vu1code_" << std::hex << hash << std::dec << ".bin. No editar.\n";
        o << "#include \"../" << (loteNodo.empty() ? "ps2_vu1_rec2.h" : "ps2_vu1_lotes.h") << "\"\n\nnamespace vu1rec\n{\n";
        o << "static const Est2 kEst[] = {\n";
        for (const St &e : ests)
        {
            o << "    {{";
            for (int r = 0; r < 32; ++r)
                o << "{" << int(e.vf[r][0]) << "," << int(e.vf[r][1]) << "," << int(e.vf[r][2]) << "," << int(e.vf[r][3]) << "},";
            o << "}, {";
            for (int r = 0; r < 16; ++r)
                o << int(e.vi[r]) << ",";
            o << "}, {" << int(e.acc[0]) << "," << int(e.acc[1]) << "," << int(e.acc[2]) << "," << int(e.acc[3]) << "}, ";
            o << int(e.fdiv) << ", " << int(e.efu[0]) << ", " << int(e.efu[1]) << ", " << int(e.efuRes) << ", " << int(e.pend) << ", "
              << int(e.bk) << ", " << int(e.nfl) << ", 0, {";
            for (int i = 0; i < e.nfl; ++i)
                o << "{" << int(e.fl[i].rem) << "," << int(e.fl[i].kind) << "," << int(e.fl[i].slot) << ",0," << hx(e.fl[i].imm) << "},";
            o << "}},\n";
        }
        o << "};\n\n";
        char name[32];
        std::snprintf(name, sizeof name, "prog2_%08x", hash);
        o << "void " << name << "(Ctx &c, uint32_t pc)\n{\n";
        o << "    VU1State &s = *c.s;\n    Regs2 R;\n";
        for (int r = 0; r < 32; ++r)
            o << "    R.v[" << r << "] = _mm_loadu_ps(s.vf[" << r << "]);\n";
        for (int r = 0; r < 16; ++r)
            o << "    R.vi[" << r << "] = s.vi[" << r << "];\n";
        o << "    R.acc = _mm_loadu_ps(s.acc);\n    R.q = s.q; R.p = s.p; R.i = s.i; R.r = s.r; R.mac = s.mac; R.clip = s.clip; R.status = s.status;\n"
             "    R.wclip = c.workingClip;\n"
             "    uint64_t cyc = c.cyc;\n    const uint64_t limit = c.limit;\n    uint64_t pmax = c.pendMax;\n"
             "    uint8_t *const mem = c.mem;\n"
             "    uint32_t fq0 = 0, fq1 = 0, fq2 = 0, fq3 = 0, diPend = 0, jt = 0, exEst = 0, exPc = 0;\n"
             "    float qPend = 0.0f, pP0 = 0.0f, pP1 = 0.0f;\n    int32_t bkVal = 0;\n    bool tk = false;\n    int exKind = 0;\n"
             "    (void)tk; (void)jt; (void)bkVal; (void)limit; (void)mem;\n";
        o << "dispatch:\n    switch ((pc & 0x3FFFu) >> 3)\n    {\n";
        for (uint32_t k = 0; k < kPairs; ++k)
            if (entrada[k] >= 0)
                o << "    case " << k << ": goto N" << entrada[k] << ";\n";
        o << "    default: exEst = 0; exPc = pc; exKind = 1; goto salir;\n    }\n";
        o << body.str();
        o << "salir:\n";
        for (int r = 1; r < 32; ++r)
            o << "    _mm_storeu_ps(s.vf[" << r << "], R.v[" << r << "]);\n";
        for (int r = 1; r < 16; ++r)
            o << "    s.vi[" << r << "] = R.vi[" << r << "];\n";
        o << "    _mm_storeu_ps(s.acc, R.acc);\n    s.q = R.q; s.p = R.p; s.i = R.i; s.r = R.r; s.mac = R.mac; s.clip = R.clip; s.status = R.status;\n"
             "    c.workingClip = R.wclip;\n    c.cyc = cyc;\n"
             "    {\n        Pend2 pd;\n        pd.fq[0] = fq0; pd.fq[1] = fq1; pd.fq[2] = fq2; pd.fq[3] = fq3;\n"
             "        pd.qPend = qPend; pd.diPend = diPend; pd.pPend[0] = pP0; pd.pPend[1] = pP1; pd.bkVal = bkVal; pd.pmax = pmax;\n"
             "        materializar2(c, kEst[exEst], cyc, pd, exKind == 1);\n    }\n"
             "    if (exKind == 1) { c.switchPc = exPc; c.salidaNueva = 1; }\n    else if (exKind == 0) c.endPc = exPc;\n}\n}\n";
        std::ofstream f(path, std::ios::binary);
        if (!f)
            return false;
        f << o.str();
        int maxPc = 0;
        for (int n : porPc)
            maxPc = std::max(maxPc, n);
        std::printf("  rec2: %d nodos (max %d por par), %d estados de salida, salidas: viejo %d cambio %d fin %d; JR: %d constantes, %d dinamicos (%d asentados); "
                    "esperas XGKICK %d, topes %d, ensanches %d, lotes %d (%d enteros)\n",
                    st.nodos, maxPc, static_cast<int>(ests.size()), st.salViejo, st.salCambio, st.salFin, st.jrConst, st.jrDin, st.jrDinAsentado,
                    st.divisiones, st.topes, st.ensanches, st.lotes, st.lotesFin);
        return true;
    }
}
