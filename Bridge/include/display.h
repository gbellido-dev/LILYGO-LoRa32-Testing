#pragma once
#include <Arduino.h>

namespace Display {
  void begin();
  // Hasta 6 líneas de ~21 caracteres. Las nulas no se pintan.
  void show(const char* l0, const char* l1 = nullptr, const char* l2 = nullptr,
            const char* l3 = nullptr, const char* l4 = nullptr,
            const char* l5 = nullptr);
  // Pantalla grande de enlace. "power" (opcional) es una línea extra en letra
  // grande, p. ej. "BAT 87%"; nula = diseño de 3 líneas de siempre.
  void showLink(const char* node, bool linked, const char* signal,
                const char* power = nullptr, bool tx = false, bool rx = false);
}
