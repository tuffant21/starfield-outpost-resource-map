// Sources: SFSE 48535cc GameForms.cpp GetFormByNumericID (1.16.244 RVA 0x5DE3B0),
// mapped to installed format-5 ID 47401. CommonLibSF 9caec209 BGSPropertySheet,
// BSTArray and BSTTuple3<TESForm*, TESForm*, SharedVal>. Use MSVC RTTI base descriptors
// to locate the property component: TESObjectACTI offset comments in that revision are stale.
#include "beacon.h"
#include "addr.h"
#include "log.h"
#include "offsets.h"
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <atomic>

namespace rs
{
    namespace
    {
        // the radius and its "live" flag as one atomic word (the float's bits, then the flag in bit 32): readers never block and never see half of an update
        std::atomic<std::uint64_t> s_packed{ 0x437A0000ull };   // 250 m, not live
        std::uint64_t Pack(const BeaconRadius& r) { std::uint32_t bits; std::memcpy(&bits, &r.metres, 4); return bits | (r.live ? 1ull << 32 : 0ull); }
        BeaconRadius Unpack(std::uint64_t v) { BeaconRadius r; const std::uint32_t bits = static_cast<std::uint32_t>(v); std::memcpy(&r.metres, &bits, 4); r.live = (v >> 32 & 1) != 0; return r; }
        constexpr std::uint32_t kBeacon = 0x2C60E9, kRadiusAV = 0x63FC5;
        struct Property { std::uintptr_t av, curve; float value; std::uint32_t padding; };
        static_assert(sizeof(Property) == 24);
        struct PropertyArray { std::uint32_t size, capacity; Property* data; };
        static_assert(sizeof(PropertyArray) == 16);

        // MSVC x64 RTTI: image-relative descriptors and non-virtual PMD member displacement.
        // No probing for a plausible game-field offset. Reject virtual bases and invalid metadata.
        std::uintptr_t PropertySheet(std::uintptr_t form, std::uintptr_t image)
        {
            const auto vt = *reinterpret_cast<const std::uintptr_t*>(form);
            const auto col = *reinterpret_cast<const std::uintptr_t*>(vt - sizeof(void*));
            const auto* c = reinterpret_cast<const std::uint32_t*>(col);
            if (c[0] != 1 || c[1] != 0 || image + c[5] != col) return 0;
            const auto* hierarchy = reinterpret_cast<const std::uint32_t*>(image + c[4]);
            if (hierarchy[2] == 0 || hierarchy[2] > 256) return 0;
            const auto* bases = reinterpret_cast<const std::uint32_t*>(image + hierarchy[3]);
            for (std::uint32_t i = 0; i < hierarchy[2]; ++i) {
                const auto* b = reinterpret_cast<const std::int32_t*>(image + bases[i]);
                const char* name = reinterpret_cast<const char*>(image + static_cast<std::uint32_t>(b[0]) + 16);
                if (std::strncmp(name, ".?AVBGSPropertySheet@@", 22) != 0) continue;
                if (b[3] != -1 || b[2] < 0 || b[2] > 4096) return 0;
                return form + b[2];
            }
            return 0;
        }

        const char* ReadRadius(float* radius)
        {
            const char* stage = "fault resolving form lookup";
            __try {
                const auto address = addr::Resolve(addr::LookupForm);
                if (!address) return "form lookup unavailable: no verified mapping for this runtime";
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT
                    || !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
                    return "form lookup is not executable";
                using Lookup = std::uintptr_t (*)(std::uint32_t);
                const auto lookup = reinterpret_cast<Lookup>(address);
                stage = "fault in verified form lookup";
                const auto beacon = lookup(kBeacon), av = lookup(kRadiusAV);
                stage = "fault validating returned form IDs";
                if (!beacon || !av) return "beacon or AVIF not loaded";
                if (*reinterpret_cast<const std::uint32_t*>(beacon + off::kFormId) != kBeacon
                    || *reinterpret_cast<const std::uint32_t*>(av + off::kFormId) != kRadiusAV)
                    return "form lookup identity mismatch";
                stage = "fault validating form RTTI";
                char name[96]{};
                if (!addr::RttiNameOf(beacon, name, sizeof(name)) || std::strcmp(name, ".?AVTESObjectACTI@@"))
                    return "beacon is not TESObjectACTI";
                if (!addr::RttiNameOf(av, name, sizeof(name)) || std::strcmp(name, ".?AVActorValueInfo@@"))
                    return "radius is not ActorValueInfo";
                stage = "fault locating property component via RTTI";
                const auto sheet = PropertySheet(beacon, reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
                if (!sheet) return "property component unavailable";
                stage = "fault reading property array";
                const auto array = *reinterpret_cast<const PropertyArray* const*>(sheet + sizeof(void*));
                if (!array || !array->data || array->size > array->capacity || array->capacity > 4096)
                    return "property array unavailable or invalid";
                bool found = false;
                for (std::uint32_t i = 0; i < array->size; ++i) {
                    stage = "fault reading radius property entry";
                    const Property& p = array->data[i];
                    if (p.av != av) continue;
                    if (found) return "duplicate radius property";
                    if (p.curve) return "curve-backed radius unsupported";
                    if (!std::isfinite(p.value) || p.value <= 0.f) return "invalid radius property value";
                    *radius = p.value;
                    found = true;
                }
                return found ? nullptr : "radius property missing";
            } __except (EXCEPTION_EXECUTE_HANDLER) { return stage; }
        }
    }

    BeaconRadius GetBeaconRadius()
    {
        return Unpack(s_packed.load(std::memory_order_acquire));
    }

    void RefreshBeaconRadius()
    {
        // Only the game thread calls this. A base record does not change while the game runs, so a good read is repeated rarely; a failed one (the form is not loaded yet) sooner.
        static DWORD last = 0;
        static bool logged = false;
        static char lastReason[96]{};
        const DWORD now = GetTickCount();
        if (logged && now - last < (Unpack(s_packed.load(std::memory_order_relaxed)).live ? 30000u : 5000u)) return;
        last = now;
        BeaconRadius next;
        const char* reason = ReadRadius(&next.metres);
        next.live = reason == nullptr;
        if (!next.live) next.metres = 250.f;
        const BeaconRadius old = Unpack(s_packed.load(std::memory_order_relaxed));
        if (!logged || next.live != old.live || next.metres != old.metres || std::strcmp(lastReason, reason ? reason : "")) {
            RS_LOG_INFO("beacon radius: ACTI %08X AVIF %08X source=%s radius=%gm reason=%s (loaded base record; no placed reference)",
                kBeacon, kRadiusAV, next.live ? "live-property-sheet" : "fallback", next.metres, reason ? reason : "read succeeded");
            std::strncpy(lastReason, reason ? reason : "", sizeof(lastReason) - 1);
            logged = true;
        }
        s_packed.store(Pack(next), std::memory_order_release);
    }
}
