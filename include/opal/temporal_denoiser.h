#pragma once
#include <opal/ray_denoise.h>

namespace opal {
class TemporalDenoiser {
    struct State;
    std::unique_ptr<State> state;

  public:
    TemporalDenoiser();
    ~TemporalDenoiser();
    bool dispatch(CommandBuffer &commands, const RayDenoiseFrame &frame);
};
}
