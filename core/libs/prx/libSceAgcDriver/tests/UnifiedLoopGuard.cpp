#include "prx/libSceAgcDriver/Graphics/include/BdaResources.hpp"
#include "BdaAbi.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace AgcDriver::Unified::Record {
void ConsumeForTest(std::span<std::byte> bytes);
bool ConsumeWatchedForTest(std::span<std::byte> bytes, bool replace, bool validate);
}

int main() {
    namespace Abi = ShaderRecompiler::BdaAbi;
    using AgcDriver::Graphics::LoopGuardTripped;
    std::vector<std::uint32_t> storage(Abi::FaultBufferBytes / sizeof(std::uint32_t));
    const auto consume = [&](Abi::FaultState state, Abi::FaultReason reason, std::uint64_t program) {
        const Abi::Fault report{state, reason, program, 4096u, 1u, 0x54u, Abi::FaultClaimed | Abi::FaultClaimOtherFaults, 0u, 0u};
        std::memcpy(storage.data(), &report, sizeof(report));
        AgcDriver::Unified::Record::ConsumeForTest(std::as_writable_bytes(std::span(storage)));
    };
    consume(Abi::FaultState::Writing, Abi::FaultReason::LoopLimit, 0x1122334455667788ull);
    consume(Abi::FaultState::Ready, Abi::FaultReason::Overflow, 0x1122334455667788ull);
    if (LoopGuardTripped()) return 1;
    for (unsigned i = 0; i < 5; ++i) consume(Abi::FaultState::Ready, Abi::FaultReason::LoopLimit, 0x1122334455667788ull);
    consume(Abi::FaultState::Ready, Abi::FaultReason::LoopLimit, 0xaabbu);
    if (!LoopGuardTripped() || storage[0] != 0u) return 2;
    const auto watched = [&](std::uint64_t program, bool replace, bool validate) {
        const Abi::Fault report{Abi::FaultState::Ready, Abi::FaultReason::LoopLimit, program, 4096u, 1u, 0x54u, Abi::FaultClaimed | Abi::FaultClaimOtherFaults, 0u, 0u};
        std::memcpy(storage.data(), &report, sizeof(report));
        return AgcDriver::Unified::Record::ConsumeWatchedForTest(std::as_writable_bytes(std::span(storage)), replace, validate) && storage[0] == 0u;
    };
    if (!watched(0xc001u, false, true)) return 3;
    if (!watched(0xc002u, true, true)) return 4;
    if (!watched(0xc003u, false, false)) return 5;
    return 0;
}
