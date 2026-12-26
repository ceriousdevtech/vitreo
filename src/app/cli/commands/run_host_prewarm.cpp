// run_host_prewarm.cpp -- see run_host_prewarm.hpp.

#include "app/cli/commands/run_host_prewarm.hpp"

#include "graphics/metal/metal_device.hpp"

#if defined(VITREO_ARCH_ARM64)
#include "core/cpu/jit/translation_store.hpp"
#endif

#include <cstdlib>

#ifdef __APPLE__
#include <CoreGraphics/CoreGraphics.h>
#endif

namespace vitreo::cli {

HostPrewarm::~HostPrewarm() {
    for (std::thread& thread : m_threads) {
        if (thread.joinable()) thread.join();
    }
}

void HostPrewarm::start() {
    const auto run = [this](auto work) { m_threads.emplace_back(work); };
#ifdef __APPLE__
    // Quartz Display Services is callable from any thread; its first call
    // connects to the window server, which AppKit's first screen query
    // would otherwise do on the main thread.
    run([] { (void)CGDisplayBounds(CGMainDisplayID()); });
#endif
    run([] { (void)graphics::MetalDevice::instance(); });
#if defined(VITREO_ARCH_ARM64)
    if (std::getenv("VITREO_NO_JIT") == nullptr) {
        run([] { (void)cpu::jit::TranslationStore::active(); });
    }
#endif
}

}  // namespace vitreo::cli
