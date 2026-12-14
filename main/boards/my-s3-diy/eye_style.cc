#include "eye_style.h"

#include <cstring>

// RGB565 helper: r/g/b are 8 bit, result is standard RGB565.
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

namespace {

// Default: bright white sclera with a deep blue iris.
const EyeStyle kDefault = {
    .name = "default",
    .background = RGB565(0, 0, 0),
    .sclera = RGB565(246, 246, 250),
    .sclera_edge = RGB565(196, 200, 212),
    .iris = RGB565(36, 96, 190),
    .iris_inner = RGB565(96, 172, 232),
    .iris_ring = RGB565(14, 34, 82),
    .pupil = RGB565(6, 8, 14),
    .highlight = RGB565(255, 255, 255),
    // Mid-tone "skin"/hood colour: the Larva-style hood and face plate need
    // to read against the black background, so this is deliberately much
    // lighter than the old near-black blink colour. Warm grey rather than
    // purple: on the real panels the old (92,70,96) rendered as a bright
    // lavender target disc around the sclera.
    .eyelid = RGB565(96, 86, 90),
};

// Dark: black sclera with a red iris (robot / terminator look).
const EyeStyle kDark = {
    .name = "dark",
    .background = RGB565(0, 0, 0),
    // Not pure black any more: with the Larva oval the eyeball silhouette
    // has to read against the dark-red face plate.
    .sclera = RGB565(38, 38, 46),
    .sclera_edge = RGB565(64, 64, 76),
    .iris = RGB565(198, 32, 28),
    .iris_inner = RGB565(240, 96, 52),
    .iris_ring = RGB565(72, 6, 6),
    .pupil = RGB565(4, 0, 0),
    .highlight = RGB565(255, 220, 200),
    .eyelid = RGB565(64, 20, 24),
};

// Cute: white sclera with a pink iris.
const EyeStyle kCute = {
    .name = "cute",
    .background = RGB565(0, 0, 0),
    .sclera = RGB565(250, 248, 250),
    .sclera_edge = RGB565(214, 202, 214),
    .iris = RGB565(214, 74, 150),
    .iris_inner = RGB565(248, 158, 206),
    .iris_ring = RGB565(96, 24, 64),
    .pupil = RGB565(14, 6, 12),
    .highlight = RGB565(255, 250, 255),
    .eyelid = RGB565(96, 58, 84),
};

const EyeStyle* const kStyles[] = {&kDefault, &kDark, &kCute};
constexpr int kStyleCount = sizeof(kStyles) / sizeof(kStyles[0]);

}  // namespace

const EyeStyle* EyeStyleDefault() { return &kDefault; }

int EyeStyleCount() { return kStyleCount; }

const EyeStyle* EyeStyleAt(int index) {
    if (index < 0 || index >= kStyleCount) {
        return nullptr;
    }
    return kStyles[index];
}

const EyeStyle* EyeStyleFind(const char* name) {
    if (name == nullptr) {
        return nullptr;
    }
    for (int i = 0; i < kStyleCount; ++i) {
        if (strcmp(kStyles[i]->name, name) == 0) {
            return kStyles[i];
        }
    }
    return nullptr;
}
