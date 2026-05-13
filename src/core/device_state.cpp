// device_state.cpp — definition of the global DeviceState singleton.

#include "device_state.hpp"

namespace mhfx::core {

DeviceState& state()
{
    static DeviceState s;
    return s;
}

} // namespace mhfx::core
