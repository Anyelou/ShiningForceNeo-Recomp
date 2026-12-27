// SFN: reproductor de los videos Sofdec (.SFD dentro de SFBGM.AFS) en el PC, con FFmpeg.
// El runtime no emula el IPU de la PS2; en su lugar el video se decodifica aqui y se muestra en la ventana
// mientras el juego espera (mwSfdGetStat devuelve PLAYING hasta que termina).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include "sfn_options.h" // SFN (22-11): videos HD (videos_hd/video_NN.mp4) y datos para los subtitulos
#include <filesystem>
#include "sfn_voices.h" // SFN (19-12): sonido japones de los videos (voices_jp/video_NN.adx)
#include "sfn_gamedata.h" // sfnModoRelease (sfn_video_prueba.txt solo en desarrollo)

extern bool (*g_sfnMovieFrameHook)(const uint8_t **px, uint32_t *w, uint32_t *h, uint64_t *seq);
extern int (*g_sfnMovieAudioPull)(int16_t *out, int frames);
extern uint32_t g_sfnMovieAudioRate;

namespace sfn_movie_impl
{
    struct Src
    {
        FILE *f;
        int64_t base, size, pos;
    };

    int readCb(void *op, uint8_t *buf, int n)
    {
        Src *s = static_cast<Src *>(op);
        const int64_t left = s->size - s->pos;
        if (left <= 0) return AVERROR_EOF;
        if (n > left) n = static_cast<int>(left);
        _fseeki64(s->f, s->base + s->pos, SEEK_SET);
        const size_t r = std::fread(buf, 1, static_cast<size_t>(n), s->f);
        if (r == 0) return AVERROR_EOF;
        s->pos += static_cast<int64_t>(r);
        return static_cast<int>(r);
    }

    int64_t seekCb(void *op, int64_t off, int wh)
    {
        Src *s = static_cast<Src *>(op);
        if (wh == AVSEEK_SIZE) return s->size;
        wh &= ~AVSEEK_FORCE;
        int64_t np = -1;
        if (wh == SEEK_SET) np = off;
        else if (wh == SEEK_CUR) np = s->pos + off;
        else if (wh == SEEK_END) np = s->size + off;
        if (np < 0 || np > s->size) return -1;
        s->pos = np;
        return np;
    }

    // SFN (19-12): fichero ADX suelto (la pista japonesa de un video). Lo descodifica FFmpeg (adpcm_adx), que lee la
    // cabecera del primer paquete.
    struct Adx
    {
        FILE *f = nullptr;
        int canales = 0, hz = 0, cab = 0;
        uint32_t muestras = 0, leidas = 0;
        bool primero = true;

        bool abrir(const char *ruta)
        {
            f = std::fopen(ruta, "rb");
            uint8_t h[20] = {};
            if (!f || std::fread(h, 1, 20, f) != 20 || h[0] != 0x80 || h[1] != 0 || h[4] != 3 || h[5] != 18 || h[6] != 4)
            {
                cerrar();
                return false;
            }
            cab = ((h[2] << 8) | h[3]) + 4;
            canales = h[7];
            hz = (h[8] << 24) | (h[9] << 16) | (h[10] << 8) | h[11];
            muestras = (static_cast<uint32_t>(h[12]) << 24) | (h[13] << 16) | (h[14] << 8) | h[15];
            if (canales < 1 || canales > 2 || hz < 8000 || hz > 48000 || cab < 24 || cab > 4096 || muestras == 0)
            {
                cerrar();
                return false;
            }
            // Pista cortada: mejor el sonido original entero.
            std::fseek(f, 0, SEEK_END);
            if (std::ftell(f) < static_cast<long>(cab + (muestras + 31u) / 32u * 18u * static_cast<uint32_t>(canales)))
            {
                std::cerr << "[sfn:mov] " << ruta << " esta incompleto: se usa el sonido original" << std::endl;
                cerrar();
                return false;
            }
            std::rewind(f);
            return true;
        }
        void cerrar()
        {
            if (f) std::fclose(f);
            f = nullptr;
        }
        double segundos() const { return hz > 0 ? static_cast<double>(leidas) / hz : 0.0; }
        // Siguiente paquete: 32 bloques por canal (1024 muestras); el primero lleva delante la cabecera.
        bool leer(AVPacket *pk)
        {
            if (!f || leidas >= muestras) return false;
            const uint32_t bloques = std::min<uint32_t>(32u, (muestras - leidas + 31u) / 32u);
            const int n = static_cast<int>(bloques) * 18 * canales + (primero ? cab : 0);
            if (av_new_packet(pk, n) < 0) return false;
            if (std::fread(pk->data, 1, static_cast<size_t>(n), f) != static_cast<size_t>(n))
            {
                av_packet_unref(pk);
                leidas = muestras;
                return false;
            }
            primero = false;
            leidas += bloques * 32u;
            return true;
        }
    };

    // SFN (27-12): las pistas japonesas vienen mas bajas en el disco que las inglesas (medido en los 13 videos con EBU R128:
    // entre 1 y 6 dB; el 16 es mono y queda 10 dB por debajo). Se suben al nivel de la inglesa. Como sus picos ya llegan al
    // maximo, un limitador con 5 ms de anticipacion baja solo los picos, sin recortarlos.
    float gananciaJp(int id)
    {
        static const struct { int id; float db; } t[] = {{2, 0.9f}, {3, 5.0f}, {4, 1.2f}, {5, 1.0f}, {6, 5.5f}, {7, 3.4f}, {8, 5.8f},
                                                         {9, 3.5f}, {11, 3.5f}, {13, 1.9f}, {14, 2.6f}, {16, 9.9f}};
        for (const auto &e : t)
            if (e.id == id) return std::pow(10.0f, e.db / 20.0f);
        return 1.0f; // el 1 ya suena mas alto que el ingles
    }
    struct Limitador
    {
        static constexpr int kV = 240; // 5 ms a 48 kHz
        float ganancia = 1.0f, suelta = 1.0f;
        std::vector<float> x = std::vector<float>(kV * 2, 0.0f), pide = std::vector<float>(kV, 1.0f), media = std::vector<float>(kV, 1.0f);
        double suma = kV;
        int p = 0;
        void pasar(int16_t *s, int n)
        {
            for (int i = 0; i < n; ++i, s += 2)
            {
                const float a = s[0] * ganancia, b = s[1] * ganancia;
                const float pico = std::max(std::fabs(a), std::fabs(b));
                const float viejoA = x[p * 2], viejoB = x[p * 2 + 1]; // entro hace kV muestras
                // La ganancia pedida es la menor de las kV + 1 ultimas muestras (con la que va a salir ahora); al volver, 150 ms.
                const float esta = pico > kTecho ? kTecho / pico : 1.0f;
                float m = std::min(esta, pide[p]);
                for (float v : pide) m = std::min(m, v);
                pide[p] = esta;
                suelta = m < suelta ? m : suelta + (m - suelta) * (1.0f / 7200.0f);
                suma += suelta - media[p];
                media[p] = suelta;
                x[p * 2] = a; x[p * 2 + 1] = b;
                p = (p + 1) % kV;
                const float g = static_cast<float>(suma / kV);
                s[0] = static_cast<int16_t>(std::lround(std::clamp(viejoA * g, -32768.0f, 32767.0f)));
                s[1] = static_cast<int16_t>(std::lround(std::clamp(viejoB * g, -32768.0f, 32767.0f)));
            }
        }
        static constexpr float kTecho = 31800.0f; // -0,26 dB
    };

    std::atomic<int> state{0}; // 0 parado, 1 reproduciendo, 2 terminado, 3 error
    std::atomic<bool> skip{false};
    std::atomic<bool> sonidoJapones{false};
    std::mutex mx;
    std::vector<uint8_t> front, back;
    uint32_t fw = 0, fh = 0;
    bool fresh = false;
    uint64_t seq = 0;
    SfnVideoInfo infoFront, infoBack; // datos de la imagen front/back (parte util, proporcion, HD, tiempo)
    std::mutex amx;
    std::deque<int16_t> aring; // PCM estereo intercalado

    int audioPull(int16_t *out, int frames)
    {
        std::lock_guard<std::mutex> lk(amx);
        const int n = std::min<int>(frames, static_cast<int>(aring.size() / 2));
        for (int i = 0; i < n * 2; ++i) { out[i] = aring.front(); aring.pop_front(); }
        return n;
    }

    bool frameHook(const uint8_t **px, uint32_t *w, uint32_t *h, uint64_t *sq)
    {
        if (state.load() != 1) return false;
        std::lock_guard<std::mutex> lk(mx);
        if (fresh) { front.swap(back); infoFront = infoBack; fresh = false; ++seq; }
        if (front.empty()) return false;
        *px = front.data(); *w = fw; *h = fh; *sq = seq;
        return true;
    }

    // Datos de la imagen que acaba de entregar frameHook (mismo hilo, la ventana).
    bool infoHook(SfnVideoInfo *info)
    {
        if (state.load() != 1) return false;
        std::lock_guard<std::mutex> lk(mx);
        if (front.empty()) return false;
        *info = infoFront;
        info->japones = sonidoJapones.load();
        return true;
    }

    void writeBmp(const char *name, const uint8_t *rgba, int w, int h)
    {
        FILE *f = std::fopen(name, "wb");
        if (!f) return;
        const int row = (w * 3 + 3) & ~3;
        const uint32_t dataSz = static_cast<uint32_t>(row * h), fileSz = 54u + dataSz;
        uint8_t hd[54] = {'B', 'M'};
        auto put32 = [&](int o, uint32_t v) { hd[o] = v & 0xff; hd[o + 1] = (v >> 8) & 0xff; hd[o + 2] = (v >> 16) & 0xff; hd[o + 3] = (v >> 24) & 0xff; };
        put32(2, fileSz); put32(10, 54); put32(14, 40); put32(18, static_cast<uint32_t>(w)); put32(22, static_cast<uint32_t>(h));
        hd[26] = 1; hd[28] = 24; put32(34, dataSz);
        std::fwrite(hd, 1, 54, f);
        std::vector<uint8_t> line(static_cast<size_t>(row), 0);
        for (int y = h - 1; y >= 0; --y)
        {
            for (int x = 0; x < w; ++x)
            {
                const uint8_t *p = rgba + (static_cast<size_t>(y) * w + x) * 4;
                line[x * 3] = p[2]; line[x * 3 + 1] = p[1]; line[x * 3 + 2] = p[0];
            }
            std::fwrite(line.data(), 1, line.size(), f);
        }
        std::fclose(f);
    }

    void run(int id, int64_t base, int64_t size)
    {
        FILE *f = std::fopen((std::string(sfnCarpetaJuego(0)) + "/SFBGM.AFS").c_str(), "rb");
        if (!f) { std::cerr << "[sfn:mov] no se abre SFBGM.AFS" << std::endl; state = 3; return; }
        Src src{f, base, size, 0};
        const int bs = 1 << 16;
        uint8_t *iob = static_cast<uint8_t *>(av_malloc(bs));
        AVIOContext *io = avio_alloc_context(iob, bs, 0, &src, &readCb, nullptr, &seekCb);
        AVFormatContext *fc = avformat_alloc_context();
        fc->pb = io;
        const AVInputFormat *inf = av_find_input_format("mpeg");
        AVCodecContext *cc = nullptr;
        AVPacket *pk = nullptr;
        AVFrame *fr = nullptr;
        SwsContext *sws = nullptr;
        int vs = -1, as = -1;
        AVCodecContext *ac = nullptr;
        SwrContext *swr = nullptr;
        Adx adx; // sonido japones (19-12)
        Limitador limitador; // solo con el sonido japones (27-12)
        int frames = 0;
        if (avformat_open_input(&fc, nullptr, inf, nullptr) < 0)
        {
            std::cerr << "[sfn:mov] avformat_open_input fallo" << std::endl;
            fc = nullptr;
            state = 3;
        }
        else
        {
            avformat_find_stream_info(fc, nullptr);
            for (unsigned i = 0; i < fc->nb_streams; ++i)
            {
                const AVCodecParameters *p = fc->streams[i]->codecpar;
                std::cerr << "[sfn:mov] stream " << i << " id=0x" << std::hex << fc->streams[i]->id << std::dec
                          << " tipo=" << p->codec_type << " codec=" << avcodec_get_name(p->codec_id)
                          << " " << p->width << "x" << p->height << std::endl;
            }
            vs = av_find_best_stream(fc, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            const AVCodec *cd = (vs >= 0) ? avcodec_find_decoder(fc->streams[vs]->codecpar->codec_id) : nullptr;
            if (cd)
            {
                cc = avcodec_alloc_context3(cd);
                avcodec_parameters_to_context(cc, fc->streams[vs]->codecpar);
                cc->thread_count = 4;
                if (avcodec_open2(cc, cd, nullptr) < 0) { avcodec_free_context(&cc); cc = nullptr; }
            }
            if (!cc) { std::cerr << "[sfn:mov] sin decodificador de video" << std::endl; state = 3; }
            as = av_find_best_stream(fc, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
            // SFN (19-12): doblaje japones: el sonido sale de voices_jp/video_NN.adx (misma duracion; comprobado que
            // arranca en el mismo instante que la pista del original).
            const std::string rutaJp = cc ? sfnVocesVideo(id) : std::string();
            if (!rutaJp.empty() && adx.abrir(rutaJp.c_str()))
            {
                if (const AVCodec *aj = avcodec_find_decoder(AV_CODEC_ID_ADPCM_ADX))
                {
                    ac = avcodec_alloc_context3(aj);
                    ac->sample_rate = adx.hz;
                    av_channel_layout_default(&ac->ch_layout, adx.canales);
                    if (avcodec_open2(ac, aj, nullptr) < 0) avcodec_free_context(&ac);
                }
                if (ac)
                {
                    as = -1; // los paquetes de sonido del original no se usan
                    sonidoJapones = true;
                    limitador.ganancia = gananciaJp(id);
                    std::cerr << "[sfn:mov] sonido japones: " << rutaJp << std::endl;
                }
                else adx.cerrar();
            }
            const AVCodec *ad = (cc && as >= 0) ? avcodec_find_decoder(fc->streams[as]->codecpar->codec_id) : nullptr;
            if (ad)
            {
                ac = avcodec_alloc_context3(ad);
                avcodec_parameters_to_context(ac, fc->streams[as]->codecpar);
                if (avcodec_open2(ac, ad, nullptr) < 0) avcodec_free_context(&ac);
            }
            if (ac)
            {
                AVChannelLayout st2;
                av_channel_layout_default(&st2, 2);
                if (swr_alloc_set_opts2(&swr, &st2, AV_SAMPLE_FMT_S16, ac->sample_rate, &ac->ch_layout, ac->sample_fmt,
                                        ac->sample_rate, 0, nullptr) < 0 || swr_init(swr) < 0)
                {
                    if (swr) swr_free(&swr);
                    avcodec_free_context(&ac);
                }
            }
            if (ac)
            {
                { std::lock_guard<std::mutex> lk(amx); aring.clear(); }
                g_sfnMovieAudioPull = &audioPull;
                g_sfnMovieAudioRate = static_cast<uint32_t>(ac->sample_rate);
                std::cerr << "[sfn:mov] audio " << ac->sample_rate << " Hz, " << ac->ch_layout.nb_channels << " canales" << std::endl;
            }
            else std::cerr << "[sfn:mov] video sin audio" << std::endl;
        }
        // SFN (22-11): video HD (videos_hd\video_NN.mp4, reescalado con IA a partir del original y ya sin franjas
        // negras). Solo aporta la imagen: el sonido sigue saliendo del original de SFBGM.AFS. Si falta o no se puede
        // abrir, se usa la imagen del original como antes.
        AVFormatContext *fv = nullptr;
        bool hd = false;
        if (cc && sfnOpciones().videosHd)
        {
            char ruta[64];
            std::snprintf(ruta, sizeof ruta, "videos_hd/video_%02d.mp4", id);
            if (FILE *k = std::fopen(ruta, "rb"))
            {
                std::fclose(k);
                AVCodecContext *ch = nullptr;
                int vh = -1;
                if (avformat_open_input(&fv, ruta, nullptr, nullptr) >= 0 && avformat_find_stream_info(fv, nullptr) >= 0)
                {
                    vh = av_find_best_stream(fv, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
                    const AVCodec *cd = (vh >= 0) ? avcodec_find_decoder(fv->streams[vh]->codecpar->codec_id) : nullptr;
                    if (cd)
                    {
                        ch = avcodec_alloc_context3(cd);
                        avcodec_parameters_to_context(ch, fv->streams[vh]->codecpar);
                        ch->thread_count = 0; // automatico: el HEVC a 1080p necesita varios hilos
                        if (avcodec_open2(ch, cd, nullptr) < 0) avcodec_free_context(&ch);
                    }
                }
                if (ch)
                {
                    avcodec_free_context(&cc);
                    cc = ch;
                    vs = vh;
                    hd = true;
                    std::cerr << "[sfn:mov] imagen HD: " << ruta << " (" << cc->width << "x" << cc->height << ")" << std::endl;
                }
                else
                {
                    std::cerr << "[sfn:mov] no se pudo abrir " << ruta << ": se usa el original" << std::endl;
                    if (fv) avformat_close_input(&fv);
                }
            }
        }
        if (cc)
        {
            AVFormatContext *vfc = hd ? fv : fc;
            AVStream *st = vfc->streams[vs];
            const double tb = av_q2d(st->time_base);
            double fps = av_q2d(st->avg_frame_rate);
            if (!(fps > 1.0 && fps < 121.0)) fps = 29.97;
            pk = av_packet_alloc();
            fr = av_frame_alloc();
            std::vector<uint8_t> rgba;
            int64_t firstPts = AV_NOPTS_VALUE;
            // SFN (22-11): el reloj del video empieza con el primer fotograma (el sonido empieza a sonar cuando la
            // ventana recibe esa imagen); asi el retraso inicial del decodificador HEVC no adelanta la imagen a la voz.
            auto t0 = std::chrono::steady_clock::now();
            bool relojEnMarcha = false;
            auto emit = [&]()
            {
                const int w = fr->width, h = fr->height;
                sws = sws_getCachedContext(sws, w, h, static_cast<AVPixelFormat>(fr->format), w, h, AV_PIX_FMT_RGBA,
                                           SWS_BILINEAR, nullptr, nullptr, nullptr);
                if (!sws) return;
                rgba.resize(static_cast<size_t>(w) * h * 4);
                uint8_t *dst[4] = {rgba.data(), nullptr, nullptr, nullptr};
                int ls[4] = {w * 4, 0, 0, 0};
                sws_scale(sws, fr->data, fr->linesize, 0, h, dst, ls);
                double t = frames / fps;
                if (!relojEnMarcha) { t0 = std::chrono::steady_clock::now(); relojEnMarcha = true; }
                const int64_t pts = fr->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE)
                {
                    if (firstPts == AV_NOPTS_VALUE) firstPts = pts;
                    t = (pts - firstPts) * tb;
                }
                const auto due = t0 + std::chrono::microseconds(static_cast<int64_t>(t * 1e6));
                const auto now = std::chrono::steady_clock::now();
                if (due > now) std::this_thread::sleep_until(due);
                {
                    std::lock_guard<std::mutex> lk(mx);
                    back = rgba; fw = static_cast<uint32_t>(w); fh = static_cast<uint32_t>(h); fresh = true;
                    SfnVideoInfo &in = infoBack;
                    in = SfnVideoInfo{};
                    in.id = id; in.hd = hd; in.t = t; in.alto = static_cast<uint32_t>(h);
                    if (hd)
                        in.aspecto = static_cast<float>(w) / static_cast<float>(h);
                    else if (id <= 16 && h == 416)
                    {
                        // Originales 00-16: imagen en las filas 52-363 (512x312 de los 512x416, que se ven como 4:3) = 16:9.
                        in.y0 = 52u; in.alto = 312u; in.aspecto = 16.0f / 9.0f;
                    }
                }
                ++frames;
                if (frames == 60) writeBmp("opening_f1.bmp", rgba.data(), w, h);
                if (frames == 600) writeBmp("opening_f2.bmp", rgba.data(), w, h);
                if (frames == 1500) writeBmp("opening_f3.bmp", rgba.data(), w, h);
                if (frames % 300 == 0)
                    std::cerr << "[sfn:mov] video " << id << " fotograma " << frames << " t=" << t << " s" << std::endl;
            };
            std::vector<int16_t> pcm;
            // Prueba (19-12): con sfn_video_pcm.txt se guarda el sonido que se entrega (estereo de 16 bits).
            FILE *volcado = !sfnModoRelease() && std::filesystem::exists("sfn_video_pcm.txt") ? std::fopen("video_pcm.raw", "wb") : nullptr;
            auto emitAudio = [&]()
            {
                const int cap = swr_get_out_samples(swr, fr->nb_samples) + 32;
                pcm.resize(static_cast<size_t>(cap) * 2);
                uint8_t *outp[1] = {reinterpret_cast<uint8_t *>(pcm.data())};
                const int got = swr_convert(swr, outp, cap, const_cast<const uint8_t **>(fr->extended_data), fr->nb_samples);
                if (got <= 0) return;
                if (limitador.ganancia > 1.0f) limitador.pasar(pcm.data(), got);
                if (volcado) std::fwrite(pcm.data(), 4, static_cast<size_t>(got), volcado);
                std::lock_guard<std::mutex> lk(amx);
                aring.insert(aring.end(), pcm.begin(), pcm.begin() + got * 2);
            };
            // SFN (19-12): un paquete del sonido japones; false cuando se acaba.
            auto leerAdx = [&]() -> bool
            {
                if (!adx.leer(pk)) return false;
                if (avcodec_send_packet(ac, pk) >= 0)
                    while (avcodec_receive_frame(ac, fr) == 0) emitAudio();
                av_packet_unref(pk);
                return true;
            };
            if (!hd)
            {
                double v0 = -1.0;
                bool finA = adx.f == nullptr;
                while (!finA && adx.segundos() < 0.5) finA = !leerAdx();
                while (!skip.load() && av_read_frame(fc, pk) >= 0)
                {
                    if (!finA && pk->stream_index == vs)
                    {
                        // El sonido japones va medio segundo por delante de la imagen, como si viniera intercalado.
                        const int64_t p = pk->dts != AV_NOPTS_VALUE ? pk->dts : pk->pts;
                        double tV = frames / fps;
                        if (p != AV_NOPTS_VALUE)
                        {
                            if (v0 < 0.0) v0 = p * tb;
                            tV = p * tb - v0;
                        }
                        AVPacket *video = av_packet_clone(pk);
                        av_packet_unref(pk);
                        while (!finA && adx.segundos() <= tV + 0.5) finA = !leerAdx();
                        av_packet_move_ref(pk, video);
                        av_packet_free(&video);
                    }
                    if (pk->stream_index == vs && avcodec_send_packet(cc, pk) >= 0)
                        while (!skip.load() && avcodec_receive_frame(cc, fr) == 0) emit();
                    else if (ac && pk->stream_index == as && avcodec_send_packet(ac, pk) >= 0)
                        while (avcodec_receive_frame(ac, fr) == 0) emitAudio();
                    av_packet_unref(pk);
                }
                while (!skip.load() && !finA) finA = !leerAdx();
            }
            else
            {
                // Dos ficheros: se lee el sonido del original hasta ir medio segundo por delante de la imagen HD, como
                // si vinieran intercalados en uno solo (el ritmo lo sigue marcando emit con el tiempo de cada fotograma).
                bool finV = false, finA = !ac;
                double tV = 0.0, tA = 0.0, v0 = -1.0, a0 = -1.0;
                const double tbA = (ac && as >= 0) ? av_q2d(fc->streams[as]->time_base) : 0.0;
                while (!skip.load() && !finV)
                {
                    if (!finA && tA <= tV + 0.5)
                    {
                        if (adx.f)
                        {
                            finA = !leerAdx();
                            tA = adx.segundos();
                            continue;
                        }
                        if (av_read_frame(fc, pk) < 0) { finA = true; continue; }
                        if (pk->stream_index == as)
                        {
                            const int64_t p = pk->pts != AV_NOPTS_VALUE ? pk->pts : pk->dts;
                            if (p != AV_NOPTS_VALUE)
                            {
                                if (a0 < 0.0) a0 = p * tbA;
                                tA = p * tbA - a0;
                            }
                            if (avcodec_send_packet(ac, pk) >= 0)
                                while (avcodec_receive_frame(ac, fr) == 0) emitAudio();
                        }
                        av_packet_unref(pk);
                        continue;
                    }
                    if (av_read_frame(fv, pk) < 0) { finV = true; break; }
                    if (pk->stream_index == vs)
                    {
                        const int64_t p = pk->dts != AV_NOPTS_VALUE ? pk->dts : pk->pts;
                        if (p != AV_NOPTS_VALUE)
                        {
                            if (v0 < 0.0) v0 = p * tb;
                            tV = p * tb - v0;
                        }
                        if (avcodec_send_packet(cc, pk) >= 0)
                            while (!skip.load() && avcodec_receive_frame(cc, fr) == 0) emit();
                    }
                    av_packet_unref(pk);
                }
                while (adx.f && !skip.load() && !finA) finA = !leerAdx();
                // resto del sonido (lo que pase de la ultima imagen)
                while (!skip.load() && !finA && av_read_frame(fc, pk) >= 0)
                {
                    if (pk->stream_index == as && avcodec_send_packet(ac, pk) >= 0)
                        while (avcodec_receive_frame(ac, fr) == 0) emitAudio();
                    av_packet_unref(pk);
                }
            }
            if (!skip.load())
            {
                avcodec_send_packet(cc, nullptr);
                while (avcodec_receive_frame(cc, fr) == 0) emit();
            }
            std::cerr << "[sfn:mov] video " << id << " fin: " << frames << " fotogramas" << (skip.load() ? " (saltado)" : "") << std::endl;
            if (volcado) std::fclose(volcado);
            // deja sonar el audio que queda (maximo 2 s) antes de dar el video por terminado
            for (int i = 0; i < 200 && !skip.load(); ++i)
            {
                { std::lock_guard<std::mutex> lk(amx); if (aring.empty()) break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            state = 2;
            g_sfnMovieAudioRate = 0u;
            { std::lock_guard<std::mutex> lk(amx); aring.clear(); }
        }
        if (sws) sws_freeContext(sws);
        if (fr) av_frame_free(&fr);
        if (swr) swr_free(&swr);
        if (ac) avcodec_free_context(&ac);
        adx.cerrar();
        if (pk) av_packet_free(&pk);
        if (cc) avcodec_free_context(&cc);
        if (fv) avformat_close_input(&fv);
        if (fc) avformat_close_input(&fc);
        else avformat_free_context(fc);
        if (io) { av_freep(&io->buffer); avio_context_free(&io); }
        std::fclose(f);
    }
}

// Arranca el video con indice id (entrada id de SFBGM.AFS). Devuelve false si no se puede.
bool sfnMovieStart(int id)
{
    using namespace sfn_movie_impl;
    if (state.load() == 1) return true;
    if (FILE *k = std::fopen("saltar_videos.txt", "r")) { std::fclose(k); std::cerr << "[sfn:mov] saltar_videos.txt: video omitido" << std::endl; return false; }
    FILE *f = std::fopen((std::string(sfnCarpetaJuego(0)) + "/SFBGM.AFS").c_str(), "rb");
    if (!f) return false;
    uint32_t hd[2] = {0, 0}, ent[2] = {0, 0};
    bool ok = std::fread(hd, 4, 2, f) == 2 && hd[0] == 0x00534641u && id >= 0 && static_cast<uint32_t>(id) < hd[1];
    if (ok)
    {
        _fseeki64(f, 8 + 8LL * id, SEEK_SET);
        ok = std::fread(ent, 4, 2, f) == 2 && ent[1] > 0;
    }
    // SFN (22-11) prueba: sfn_video_prueba.txt con un numero pone ese video en lugar del que pide el juego (no en la
    // version publicada).
    if (!sfnModoRelease())
        if (FILE *k = std::fopen("sfn_video_prueba.txt", "r"))
        {
            int n = -1;
            if (ok && std::fscanf(k, "%d", &n) == 1 && n >= 0 && static_cast<uint32_t>(n) < hd[1] && n != id)
            {
                _fseeki64(f, 8 + 8LL * n, SEEK_SET);
                ok = std::fread(ent, 4, 2, f) == 2 && ent[1] > 0;
                std::cerr << "[sfn:mov] sfn_video_prueba.txt: video " << n << " en lugar del " << id << std::endl;
                id = n;
            }
            std::fclose(k);
        }
    std::fclose(f);
    if (!ok) return false;
    g_sfnMovieFrameHook = &frameHook;
    g_sfnMovieInfoHook = &infoHook;
    sonidoJapones = false;
    skip = false;
    {
        std::lock_guard<std::mutex> lk(mx);
        front.clear(); back.clear(); fresh = false;
    }
    state = 1;
    std::cerr << "[sfn:mov] reproduciendo video " << id << " (" << ent[1] << " bytes)" << std::endl;
    std::thread(run, id, static_cast<int64_t>(ent[0]), static_cast<int64_t>(ent[1])).detach();
    return true;
}

int sfnMovieState() { return sfn_movie_impl::state.load(); }
void sfnMovieSkip() { if (sfn_movie_impl::state.load() == 1) sfn_movie_impl::skip = true; }
