#pragma once

/**
 * Umbrella header for Cordis-cpp.
 *
 * Includes the complete spatiotemporal plugin runtime:
 *   - utils.hpp     (TransparentHash, Disposer, ResourceGuard, MmapHandle, Concepts)
 *   - events.hpp    (Typed reader-writer EventEmitter)
 *   - service.hpp   (Zero-overhead ServiceRegistry & Service base class)
 *   - fiber.hpp     (Atomic FiberState lifecycle & LIFO effect stack)
 *   - component.hpp (ComponentRegistry & runtime hot-swapping)
 *   - context.hpp   (Hierarchical Context tree with isolate/exclude/plugin/effect)
 */

#include <cordis/component.hpp>
#include <cordis/context.hpp>
#include <cordis/events.hpp>
#include <cordis/fiber.hpp>
#include <cordis/service.hpp>
#include <cordis/utils.hpp>

namespace cordis {

inline constexpr int kVersionMajor = 4;
inline constexpr int kVersionMinor = 0;
inline constexpr int kVersionPatch = 0;
inline constexpr std::string_view kVersionString = "4.0.0";

} // namespace cordis
