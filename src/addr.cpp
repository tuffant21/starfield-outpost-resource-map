#include "addr.h"
#include "log.h"
#include "saferead.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace rs::addr
{
	namespace
	{
		struct IdInfo { std::uint32_t libId; std::uint32_t expectedRva; const char* label; };
		constexpr IdInfo kInfo[kIdCount] = {
#define RS_ADDR_INFO(name, id, rva, label) { id, rva, label },
			RS_ADDR_IDS(RS_ADDR_INFO)
#undef RS_ADDR_INFO
		};

		std::uintptr_t        g_base = 0;
		std::uint32_t         g_imageSize = 0;
		std::uintptr_t        g_resolved[kIdCount]{};   // absolute address per ID (0 = unknown / gated off), filled once by Init
		bool                  g_haveLib = false;
		std::uint32_t         g_major = 0, g_minor = 0, g_build = 0;
		std::string           g_libName;

		// Reads the offsets of the IDs this plugin uses straight from the library file (no copy of the whole table: the file holds over a
		// million entries). rva[i] stays 0 when the file is missing, malformed, or has no such ID.
		void LoadLibraryFile(std::uint32_t (&rva)[kIdCount])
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
			if (!f) { RS_LOG_ERROR("address library: %s not found", g_libName.c_str()); return; }
			constexpr std::uint32_t kMaxEntries = 8000000;   // the real file holds about 1.3 million; anything far beyond that is not a version library
			std::uint8_t hdr[0x60]{};
			bool ok = fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr);
			std::uint32_t fmt = 0, count = 0;
			if (ok) {
				std::memcpy(&fmt, hdr, 4);
				std::memcpy(&count, hdr + 0x5C, 4);
				std::uint32_t v[3];
				std::memcpy(v, hdr + 4, 12);
				_fseeki64(f, 0, SEEK_END);
				const long long size = _ftelli64(f);
				ok = fmt == 5 && v[0] == g_major && v[1] == g_minor && v[2] == g_build && count > 1000 && count < kMaxEntries && size == 0x60 + 4ll * count;
				if (!ok) RS_LOG_ERROR("address library: %s has an unexpected layout (format %u, %u entries, %lld bytes)", g_libName.c_str(), fmt, count, size);
			}
			for (int i = 0; ok && i < kIdCount; ++i) {
				if (kInfo[i].libId >= count) continue;
				std::uint32_t v = 0;
				if (_fseeki64(f, 0x60 + 4ll * kInfo[i].libId, SEEK_SET) != 0 || fread(&v, 4, 1, f) != 1) ok = false;
				else rva[i] = v;
			}
			fclose(f);
			if (!ok) { std::memset(rva, 0, sizeof(rva)); return; }
			g_haveLib = true;
			RS_LOG_INFO("address library: loaded %s (%u entries)", g_libName.c_str(), count);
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

		// Calls found(subobjectOffset, vtableAddress) for every vtable of the class with this RTTI name, in image order.
		// Layout: TypeDescriptor { vftable, spare = 0, name[] }; CompleteObjectLocator { signature = 1, offset, cdOffset, pTypeDescriptor, pClassDescriptor, pSelf };
		// the vtable starts right after the pointer to its locator.
		template <class F>
		void ForEachVtable(const char* rttiName, F&& found)
		{
			const size_t m = std::strlen(rttiName) + 1;   // include the terminating NUL so ".?AVFoo@@" does not match ".?AVFooBar@@"
			Sec rdata{};
			if (!GetSection(".rdata", rdata)) return;
			for (const char* sname : { ".data", ".rdata" }) {
				Sec s{};
				if (!GetSection(sname, s)) continue;
				size_t from = 0;
				for (;;) {
					const size_t pos = FindBytes(s.p, s.n, reinterpret_cast<const std::uint8_t*>(rttiName), m, from);
					if (pos == kNone) break;
					from = pos + 1;
					std::uint64_t spare = 1;
					if (pos < 0x10 || !SafeRead(s.p + pos - 8, spare) || spare != 0) continue;
					const std::uint32_t tdRva = s.rva + static_cast<std::uint32_t>(pos) - 0x10;
					size_t k = 0;
					while ((k = FindDword(rdata.p, rdata.n, tdRva, k)) != kNone) {
						const size_t col = k - 0xC;
						k += 4;
						if (col > rdata.n || col + 0x18 > rdata.n) continue;
						std::uint32_t sig = 0, off = 1, self = 0;
						if (!SafeRead(rdata.p + col, sig) || !SafeRead(rdata.p + col + 4, off) || !SafeRead(rdata.p + col + 0x14, self)) continue;
						const std::uint32_t colRva = rdata.rva + static_cast<std::uint32_t>(col);
						if (sig != 1 || self != colRva) continue;
						const size_t vt = FindQword(rdata.p, rdata.n, static_cast<std::uint64_t>(g_base) + colRva, 0);
						if (vt != kNone) found(off, g_base + rdata.rva + vt + 8);
					}
				}
			}
		}

		// Every vtable per RTTI name, scanned once (a name with no vtable is cached as empty too: a failed lookup repeated from a loop would
		// rescan the whole image each time).
		const std::vector<VtableAt>& VtablesOf(const char* rttiName)
		{
			static std::mutex mu;
			static std::unordered_map<std::string, std::vector<VtableAt>> cache;
			std::lock_guard lk(mu);
			auto it = cache.find(rttiName);
			if (it != cache.end()) return it->second;
			std::vector<VtableAt> list;
			ForEachVtable(rttiName, [&](std::uint32_t off, std::uintptr_t vt) { list.push_back({ off, vt }); });
			return cache.emplace(rttiName, std::move(list)).first->second;   // node-based map: the reference stays valid
		}
	}

	std::uint32_t AddressLibraryId(Id id) { return id < kIdCount ? kInfo[id].libId : 0; }

	void Init(std::uint32_t packedRuntime)
	{
		g_base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
		auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
		g_imageSize = reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew)->OptionalHeader.SizeOfImage;
		g_major = packedRuntime >> 24; g_minor = (packedRuntime >> 16) & 0xFF; g_build = (packedRuntime >> 4) & 0xFFF;
		RS_LOG_INFO("game version %u.%u.%u", g_major, g_minor, g_build);
		g_haveLib = false;
		std::uint32_t rva[kIdCount]{};
		LoadLibraryFile(rva);
		const bool verifiedVersion = g_major == 1 && g_minor == 16 && g_build == 244;
		for (int i = 0; i < kIdCount; ++i) {
			g_resolved[i] = 0;
			// The gated IDs are independently verified for 1.16.244 only.
			if (kInfo[i].expectedRva && (!verifiedVersion || rva[i] != kInfo[i].expectedRva)) continue;
			if (!rva[i] || rva[i] >= g_imageSize) continue;
			g_resolved[i] = g_base + rva[i];
		}
	}

	std::uintptr_t Resolve(Id id) { return id < kIdCount ? g_resolved[id] : 0; }

	bool ReadPtr(std::uintptr_t address, std::uintptr_t& out) { return SafeRead(address, out); }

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
		for (const VtableAt& v : VtablesOf(rttiName)) if (v.offset == 0) return v.vtable;
		return 0;
	}

	int FindAllVtablesByRtti(const char* rttiName, VtableAt* out, int max)
	{
		if (!g_base || !rttiName) return 0;
		const std::vector<VtableAt>& all = VtablesOf(rttiName);
		const int count = static_cast<int>(all.size()) < max ? static_cast<int>(all.size()) : max;
		for (int i = 0; i < count; ++i) out[i] = all[i];
		return count;
	}

	void LogSelfTest()
	{
		const char* how = g_haveLib ? "address library" : "none";
		for (int i = 0; i < kIdCount; ++i) {
			const std::uintptr_t a = g_resolved[i];
			if (a) RS_LOG_DEBUG("self-test: %-28s id %-7u -> base+0x%llX (%s)", kInfo[i].label, kInfo[i].libId, static_cast<unsigned long long>(a - g_base), how);
			else   RS_LOG_WARN("self-test: %-28s id %-7u -> NOT AVAILABLE for this game version", kInfo[i].label, kInfo[i].libId);
		}
	}
}
