#pragma once
#include <opal/opal.h>

namespace opal {
enum class Reconstruction { None, DLSS, FSR2 };

struct ReconstructionFrame {
    Texture *color, *depth, *motion, *output;
    float jitterX, jitterY, nearPlane, farPlane, verticalFov, milliseconds;
    bool reset;
};

class SuperResolution {
    struct State;
    std::unique_ptr<State> state;

  public:
    SuperResolution();
    ~SuperResolution();
    static bool available();
    static float jitter(unsigned index, unsigned base) {
        float value = 0.f, factor = 1.f;
        while (index && base > 1) {
            factor /= float(base);
            value += factor * float(index % base);
            index /= base;
        }
        return value - .5f;
    }
    Reconstruction dispatch(CommandBuffer &commands, const ReconstructionFrame &frame);
};
}
