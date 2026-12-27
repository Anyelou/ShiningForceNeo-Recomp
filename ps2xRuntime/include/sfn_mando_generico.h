#pragma once
// SFN (22-12): reparto de botones para los mandos que GLFW no tiene en su lista (por ejemplo un 8BitDo Pro 3 por
// Bluetooth): sin el, raylib ve el mando pero ningun boton. Devuelve una linea en el formato de esa lista, que se le
// pasa a glfwUpdateGamepadMappings. Aqui solo va el calculo, para poder probarlo sin un mando.
#include <cstdio>
#include <cstring>
#include <string>

// guid: el de GLFW; ejes/nEjes: valores en reposo; nBotones: sin contar las crucetas; nCrucetas: crucetas ("hats").
inline std::string sfnMandoGenerico(const char *guid, const float *ejes, int nEjes, int nBotones, int nCrucetas)
{
    if (!guid || std::strlen(guid) != 32 || nEjes < 2 || nBotones < 4)
        return {};
    // En Windows, "03000000" + fabricante (los bytes al reves): 2DC8 = 8BitDo, con A/B y X/Y como en Nintendo.
    const bool ochoBit = std::strncmp(guid + 8, "c82d", 4) == 0;
    // 15 botones o mas: orden HID/Android (A B C X Y Z L1 R1 L2 R2 Select Start Guia L3 R3).
    // Menos: orden clasico de los mandos USB (cuadrado, cruz, circulo, triangulo, L1 R1 L2 R2 Select Start L3 R3).
    const bool android = ochoBit || nBotones >= 15;
    struct Par { const char *nombre; int boton; };
    const Par kOcho[] = {{"a", 1}, {"b", 0}, {"x", 4}, {"y", 3}};
    const Par kAndroid[] = {{"a", 0}, {"b", 1}, {"x", 3}, {"y", 4}};
    const Par kAndroidResto[] = {{"leftshoulder", 6}, {"rightshoulder", 7}, {"lefttrigger", 8}, {"righttrigger", 9},
                                 {"back", 10}, {"start", 11}, {"guide", 12}, {"leftstick", 13}, {"rightstick", 14}};
    const Par kClasico[] = {{"a", 1}, {"b", 2}, {"x", 0}, {"y", 3}};
    const Par kClasicoResto[] = {{"leftshoulder", 4}, {"rightshoulder", 5}, {"lefttrigger", 6}, {"righttrigger", 7},
                                 {"back", 8}, {"start", 9}, {"leftstick", 10}, {"rightstick", 11}, {"guide", 12}};
    std::string s = std::string(guid) + ",SFN generic,";
    // GLFW descarta la linea entera si nombra un boton o un eje que el mando no tiene.
    const auto pon = [&](const Par &p) {
        if (p.boton < nBotones)
            s += std::string(p.nombre) + ":b" + std::to_string(p.boton) + ",";
    };
    for (const Par &p : ochoBit ? kOcho : (android ? kAndroid : kClasico))
        pon(p);
    for (const Par &p : android ? kAndroidResto : kClasicoResto)
        pon(p);
    s += "leftx:a0,lefty:a1,";
    // Stick derecho: los dos primeros ejes que en reposo estan cerca del centro. Los gatillos descansan en un extremo.
    int der[2] = {-1, -1}, n = 0;
    for (int e = 2; e < nEjes && n < 2; ++e)
        if (ejes[e] > -0.6f && ejes[e] < 0.6f)
            der[n++] = e;
    if (n == 2)
        s += "rightx:a" + std::to_string(der[0]) + ",righty:a" + std::to_string(der[1]) + ",";
    if (nCrucetas > 0)
        s += "dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,";
    s += "platform:Windows,";
    return s;
}
