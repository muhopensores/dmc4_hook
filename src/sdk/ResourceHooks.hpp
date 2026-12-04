#pragma once
// resource_hooks - one hook on sResource::create (0x8DF530) for everything that needs it. MinHook takes one hook per
// address, so code that wants to see or change resource requests adds a listener here instead of hooking it itself
// (the plugin plan's "shared hook points", Vibed/Plugins/README.md; custom resource loading builds on it too).
//
// sResource::create: eax = the sResource; stack: DTI, path (or a resource id), flags; returns the cResource (eax);
// retn 0Ch. Called from the game thread and the loader threads: listeners must be cheap and thread-safe.
#include <cstdint>

namespace resource_hooks {

// Before the call, with its stack arguments: args[0] the DTI, args[1] the path (or an id below 0x10000), args[2] the
// flags. A listener may rewrite them (a path it puts there must stay valid). Listeners run in the order added.
using Before = void (*)(uintptr_t* args);
// After the call, with the cResource it returned (null on failure).
using After = void (*)(uintptr_t resource);

// Up to 8 of each; returns false when full. Adding is safe while the hook runs (start-up, game thread).
bool add_before(Before fn);
bool add_after(After fn);

// Installs the hook once (the first caller does). False when it can't: the entry isn't the game's own bytes (someone
// else hooked it) or MinHook refused.
bool install();
bool installed();

} // namespace resource_hooks
