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
    Reconstruction dispatch(CommandBuffer &commands, const ReconstructionFrame &frame);
};
}
