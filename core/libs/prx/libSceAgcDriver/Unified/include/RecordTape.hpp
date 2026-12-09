#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDTAPE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_RECORDTAPE_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include <string>

namespace AgcDriver::Unified::RecordTape {

[[nodiscard]] bool CensusActive();
void NoteOperation(const Resolve::ResolvedDraw& resolved, bool dispatch);
void NoteFrame();
[[nodiscard]] std::string CensusLine();

}

#endif
