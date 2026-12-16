#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYRUNINFO_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_EXECUTION_INCLUDE_OVERLAYRUNINFO_HPP

#include <string>
#include <string_view>
#include <vector>

namespace AgcDriver {

// One run flag as the overlay shows it. Screenshots are shared, so a path shows its file name only, and secrets, account names, addresses
// and the host user name are never shown.
std::string FormatOverlayRunFlag(std::string_view name, std::string_view value, std::string_view hostUser);

// The APS5_ and ANYPS5_ settings among "NAME=value" entries, formatted and sorted by name.
std::vector<std::string> OverlayRunFlags(const std::vector<std::string>& environment, std::string_view hostUser);

// The revision, branch, build type, compiler and date of this build.
std::string OverlayBuildText();

// OverlayRunFlags of this process.
std::vector<std::string> CurrentOverlayRunFlags();

}

#endif
