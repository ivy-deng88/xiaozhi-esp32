#ifndef _MY_S3_DIY_EYE_STYLE_H_
#define _MY_S3_DIY_EYE_STYLE_H_

#include <cstdint>

// Colour set for the procedural eye renderer.
//
// Step 3a ships a procedural (math drawn) eye so that no multi-hundred-KB image
// tables have to live in the app partition. Swapping the look is a matter of
// selecting another EyeStyle - see eye_style.cc. Asset based styles (RoPet's
// photoreal eye) can be added later behind the same interface.
struct EyeStyle {
    const char* name;
    uint16_t background;   // corners outside the eyeball
    uint16_t sclera;       // the white of the eye
    uint16_t sclera_edge;  // slightly darkened rim of the sclera
    uint16_t iris;         // outer iris
    uint16_t iris_inner;   // inner iris, blended towards the pupil
    uint16_t iris_ring;    // limbal ring around the iris
    uint16_t pupil;
    uint16_t highlight;
    uint16_t eyelid;  // colour covering the eye while blinking
};

const EyeStyle* EyeStyleDefault();
const EyeStyle* EyeStyleFind(const char* name);
int EyeStyleCount();
const EyeStyle* EyeStyleAt(int index);

#endif  // _MY_S3_DIY_EYE_STYLE_H_
