#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_DRAW_DEPTHCOPYDRAW_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_DRIVER_DRAW_DEPTHCOPYDRAW_HPP

#include "prx/libSceAgcDriver/Graphics/include/State.hpp"

namespace AgcDriver::DriverDetail {

QueueState DepthCopyDraw(const QueueState& queue, const Graphics::DepthCopyPass& copy);

}

#endif
