#pragma once
// Support for unloading the plugin (hot reload): every MinHook detour counts itself in while it runs, so shutdown can disable the
// hooks and then wait until no thread is still executing plugin code before the module is freed.
#include <atomic>

namespace rs
{
	inline std::atomic<bool> g_stopping{ false };   // set when shutdown begins: detours only forward to the original function
	inline std::atomic<int>  g_inFlight{ 0 };       // number of threads currently inside a detour

	struct InFlight
	{
		InFlight() { g_inFlight.fetch_add(1, std::memory_order_acq_rel); }
		~InFlight() { g_inFlight.fetch_sub(1, std::memory_order_acq_rel); }
		InFlight(const InFlight&) = delete;
		InFlight& operator=(const InFlight&) = delete;
	};
}
