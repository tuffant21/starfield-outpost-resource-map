#include "addr.h"
#include "log.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace rs::addr
{
	namespace
	{
		std::uintptr_t        g_base = 0;
		std::uint32_t         g_imageSize = 0;
		std::vector<std::uint32_t> g_offsets;      // Address Library: offset (RVA) by ID
		bool                  g_haveLib = false;
		std::uint32_t         g_major = 0, g_minor = 0, g_build = 0;
		std::string           g_libName;

		void LoadLibraryFile()
		{
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			std::wstring dir = exe;
			dir = dir.substr(0, dir.find_last_of(L"\\/"));
			wchar_t name[96];
			swprintf(name, 96, L"\\Data\\SFSE\\Plugins\\versionlib-%u-%u-%u-0.bin", g_major, g_minor, g_build);
			g_libName.clear();
			for (const wchar_t* c = name + 1; *c; ++c) g_libName += static_cast<char>(*c);

			FILE* f = _wfopen((dir + name).c_str(), L"rb");
			if (!f) { Log("address library: %s not found", g_libName.c_str()); return; }
			std::uint8_t hdr[0x60]{};
			bool ok = fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
			std::uint32_t fmt = 0, count = 0;
			if (ok) {
				std::memcpy(&fmt, hdr, 4);
				std::memcpy(&count, hdr + 0x5C, 4);
				std::uint32_t v[3];
				std::memcpy(v, hdr + 4, 12);
				fseek(f, 0, SEEK_END);
				const long size = ftell(f);
				ok = fmt == 5 && v[0] == g_major && v[1] == g_minor && v[2] == g_build && count > 1000 && count < 20000000 && static_cast<long long>(size) == 0x60 + 4ll * count;
				if (!ok) Log("address library: %s has an unexpected layout (format %u, %u entries, %ld bytes)", g_libName.c_str(), fmt, count, size);
			}
			if (ok) {
				fseek(f, 0x60, SEEK_SET);
				g_offsets.resize(count);
				ok = fread(g_offsets.data(), 4, count, f) == count;
			}
			fclose(f);
			if (!ok) { g_offsets.clear(); return; }
			g_haveLib = true;
			Log("address library: loaded %s (%u entries)", g_libName.c_str(), count);
		}

		// --- RTTI scanning (SEH-guarded helpers use only plain data) ---
		constexpr size_t kNone = static_cast<size_t>(-1);

		size_t FindBytes(const std::uint8_t* p, size_t n, const std::uint8_t* pat, size_t m, size_t from)
		{
			__try {
				for (size_t i = from; i + m <= n; ) {
					const void* h = std::memchr(p + i, pat[0], n - m + 1 - i);
					if (!h) return kNone;
					i = static_cast<const std::uint8_t*>(h) - p;
					if (std::memcmp(p + i, pat, m) == 0) return i;
					++i;
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {}
			return kNone;
		}
		size_t FindDword(const std::uint8_t* p, size_t n, std::uint32_t v, size_t from)
		{
			__try { for (size_t i = (from + 3) & ~size_t(3); i + 4 <= n; i += 4) if (*reinterpret_cast<const std::uint32_t*>(p + i) == v) return i; }
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return kNone;
		}
		size_t FindQword(const std::uint8_t* p, size_t n, std::uint64_t v, size_t from)
		{
			__try { for (size_t i = (from + 7) & ~size_t(7); i + 8 <= n; i += 8) if (*reinterpret_cast<const std::uint64_t*>(p + i) == v) return i; }
			__except (EXCEPTION_EXECUTE_HANDLER) {}
			return kNone;
		}
		bool Rd32(const std::uint8_t* p, std::uint32_t& out)
		{
			__try { std::memcpy(&out, p, 4); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}
		bool Rd64(const std::uint8_t* p, std::uint64_t& out)
		{
			__try { std::memcpy(&out, p, 8); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}

		struct Sec { const std::uint8_t* p; size_t n; std::uint32_t rva; };
		bool GetSection(const char* name, Sec& out)
		{
			auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
			auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
			auto* s = IMAGE_FIRST_SECTION(nt);
			for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
				if (std::strncmp(reinterpret_cast<const char*>(s[i].Name), name, 8) == 0) {
					out = { reinterpret_cast<const std::uint8_t*>(g_base + s[i].VirtualAddress), s[i].Misc.VirtualSize, s[i].VirtualAddress };
					return true;
				}
			return false;
		}
	}

	void Init(std::uint32_t packedRuntime)
	{
		g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
		g_imageSize = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew)->OptionalHeader.SizeOfImage;
		g_major = packedRuntime >> 24; g_minor = (packedRuntime >> 16) & 0xFF; g_build = (packedRuntime >> 4) & 0xFFF;
		Log("game version %u.%u.%u", g_major, g_minor, g_build);
		LoadLibraryFile();
	}

	std::uintptr_t Resolve(Id id)
	{
		if (!g_base) return 0;
		std::uint32_t rva = 0;
		if (g_haveLib && id < g_offsets.size()) rva = g_offsets[id];
		if (!rva || rva >= g_imageSize) return 0;
		return g_base + rva;
	}

	bool ReadPtr(std::uintptr_t address, std::uintptr_t& out)
	{
		__try { out = *reinterpret_cast<const std::uintptr_t*>(address); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	bool RttiNameOf(std::uintptr_t object, char* out, int cap)
	{
		if (cap <= 0) return false;
		std::strncpy(out, "?", cap); out[cap - 1] = 0;
		__try {
			const std::uintptr_t vt = *reinterpret_cast<const std::uintptr_t*>(object);
			const std::uintptr_t col = *reinterpret_cast<const std::uintptr_t*>(vt - 8);                      // complete object locator
			const std::uint32_t typeDescRva = *reinterpret_cast<const std::uint32_t*>(col + 12);
			const char* name = reinterpret_cast<const char*>(g_base + typeDescRva + 16);                    // type descriptor: vtable ptr, spare ptr, then the name
			int i = 0;
			for (; i < cap - 1 && name[i]; ++i) out[i] = name[i];
			out[i] = 0;
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	std::uintptr_t FindVtableByRtti(const char* rttiName)
	{
		if (!g_base || !rttiName) return 0;
		const size_t m = std::strlen(rttiName) + 1;   // include the terminating NUL so ".?AVFoo@@" does not match ".?AVFooBar@@"
		Sec rdata{};
		if (!GetSection(".rdata", rdata)) return 0;
		for (const char* sname : { ".data", ".rdata" }) {
			Sec s{};
			if (!GetSection(sname, s)) continue;
			size_t from = 0;
			for (;;) {
				const size_t pos = FindBytes(s.p, s.n, reinterpret_cast<const std::uint8_t*>(rttiName), m, from);
				if (pos == kNone) break;
				from = pos + 1;
				std::uint64_t spare = 1;
				if (pos < 0x10 || !Rd64(s.p + pos - 8, spare) || spare != 0) continue;       // TypeDescriptor: { vftable, spare = 0, name[] }
				const std::uint32_t tdRva = s.rva + static_cast<std::uint32_t>(pos) - 0x10;
				// CompleteObjectLocator { signature=1, offset=0, cdOffset, pTypeDescriptor, pClassDescriptor, pSelf }
				size_t k = 0;
				while ((k = FindDword(rdata.p, rdata.n, tdRva, k)) != kNone) {
					const size_t col = k - 0xC;
					k += 4;
					if (col > rdata.n || col + 0x18 > rdata.n) continue;
					std::uint32_t sig = 0, off = 1, self = 0;
					if (!Rd32(rdata.p + col, sig) || !Rd32(rdata.p + col + 4, off) || !Rd32(rdata.p + col + 0x14, self)) continue;
					const std::uint32_t colRva = rdata.rva + static_cast<std::uint32_t>(col);
					if (sig != 1 || off != 0 || self != colRva) continue;
					const size_t vt = FindQword(rdata.p, rdata.n, static_cast<std::uint64_t>(g_base) + colRva, 0);
					if (vt != kNone) return g_base + rdata.rva + vt + 8;                      // the vtable starts right after the COL pointer
				}
			}
		}
		return 0;
	}

	int FindAllVtablesByRtti(const char* rttiName, VtableAt* out, int max)
	{
		int count = 0;
		if (!g_base || !rttiName) return 0;
		const size_t m = std::strlen(rttiName) + 1;
		Sec rdata{};
		if (!GetSection(".rdata", rdata)) return 0;
		for (const char* sname : { ".data", ".rdata" }) {
			Sec s{};
			if (!GetSection(sname, s)) continue;
			size_t from = 0;
			for (;;) {
				const size_t pos = FindBytes(s.p, s.n, reinterpret_cast<const std::uint8_t*>(rttiName), m, from);
				if (pos == kNone) break;
				from = pos + 1;
				std::uint64_t spare = 1;
				if (pos < 0x10 || !Rd64(s.p + pos - 8, spare) || spare != 0) continue;
				const std::uint32_t tdRva = s.rva + static_cast<std::uint32_t>(pos) - 0x10;
				size_t k = 0;
				while ((k = FindDword(rdata.p, rdata.n, tdRva, k)) != kNone) {
					const size_t col = k - 0xC;
					k += 4;
					if (col > rdata.n || col + 0x18 > rdata.n) continue;
					std::uint32_t sig = 0, off = 0, self = 0;
					if (!Rd32(rdata.p + col, sig) || !Rd32(rdata.p + col + 4, off) || !Rd32(rdata.p + col + 0x14, self)) continue;
					const std::uint32_t colRva = rdata.rva + static_cast<std::uint32_t>(col);
					if (sig != 1 || self != colRva) continue;
					const size_t vt = FindQword(rdata.p, rdata.n, static_cast<std::uint64_t>(g_base) + colRva, 0);
					if (vt != kNone && count < max) out[count++] = { off, g_base + rdata.rva + vt + 8 };
				}
			}
		}
		return count;
	}

	void LogSelfTest()
	{
		struct E { Id id; const char* name; };
		static const E list[] = {
			{ QueryAt, "queryAt" }, { GetPlanet, "getPlanet" }, { Free, "free" }, { SurfaceMapUpdate, "SurfaceMapState::Update" },
			{ GlobalG, "world global G" }, { BoundsObject, "surface map bounds object" }, { BoundsK, "bounds K" }, { BoundsMargin, "bounds margin" },
			{ PlayerVtable, "PlayerCharacter vtable" }, { SurfaceMapVtable, "SurfaceMapState vtable" }, { PlayerPointer, "player pointer global" }, { PlayerCamera, "PlayerCamera singleton" }, { UiGlobal, "UI object global" },
			{ GfxObjectRelease, "GFx ObjectRelease" }, { GfxHasMember, "GFx HasMember" }, { GfxSetText, "GFx SetText" }, { GfxGetMember, "GFx GetMember" }, { GfxSetMember, "GFx SetMember" }, { GfxInvoke, "GFx Invoke" }, { GfxVisitMembers, "GFx VisitMembers" }, { GfxAttachMovie, "GFx AttachMovie" },
		};
		const char* how = g_haveLib ? "address library" : "none";
		for (const auto& e : list) {
			const std::uintptr_t a = Resolve(e.id);
			if (a) Log("self-test: %-28s id %-7u -> base+0x%llX (%s)", e.name, static_cast<unsigned>(e.id), static_cast<unsigned long long>(a - g_base), how);
			else   Log("self-test: %-28s id %-7u -> NOT AVAILABLE for this game version", e.name, static_cast<unsigned>(e.id));
		}
	}
}
