#pragma once

#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include <string>
#include <string_view>

namespace core {

// Cinnabar's native Windows ABI is independent of the C++ bootstrap ABI.
inline llvm::Triple native_target_triple() {
    llvm::Triple triple{llvm::Triple::normalize(llvm::sys::getDefaultTargetTriple())};
#ifdef _WIN32
    triple.setVendor(llvm::Triple::PC);
    triple.setOS(llvm::Triple::Win32);
    triple.setEnvironment(llvm::Triple::MSVC);
#endif
    return triple;
}
inline bool native_target_matches(const llvm::Triple& target) {
    const auto host = native_target_triple();
    return target.getArch() == host.getArch() && target.getOS() == host.getOS() &&
        target.getEnvironment() == host.getEnvironment() && target.getObjectFormat() == host.getObjectFormat();
}

inline llvm::Triple resolve_target_triple(std::string_view spelling) {
    return spelling == "host" ? native_target_triple() :
        llvm::Triple{llvm::Triple::normalize(std::string(spelling))};
}

inline bool x64_windows_linux_target(const llvm::Triple& target) {
    if (target.getArch() != llvm::Triple::x86_64) return false;
    return (target.isWindowsMSVCEnvironment() && target.getObjectFormat() == llvm::Triple::COFF) ||
        (target.isOSLinux() && target.getEnvironment() == llvm::Triple::GNU &&
            target.getObjectFormat() == llvm::Triple::ELF);
}

inline bool supported_target_triple(const llvm::Triple& target) {
    // The existing bootstrap initializes the native LLVM architecture only.
    // The first cross-target milestone is same-architecture x86-64 objects.
    return native_target_matches(target) ||
        (x64_windows_linux_target(native_target_triple()) && x64_windows_linux_target(target));
}

inline std::string_view target_os_define(const llvm::Triple& target) {
    if (target.isOSWindows()) return "WINDOWS";
    if (target.isOSLinux()) return "LINUX";
    if (target.isMacOSX()) return "MACOS";
    return {};
}

} // namespace core
