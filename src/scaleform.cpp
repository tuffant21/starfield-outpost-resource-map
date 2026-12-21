// Guarded access to the game's Scaleform GFx movies. See scaleform.h for the rules.
#include "scaleform.h"
#include "addr.h"
#include "log.h"
#include "saferead.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <mutex>

namespace rs::gfx
{
	namespace
	{
		constexpr int kMenuObj = 0x58;           // IMenu::menuObj: the menu's root object (a Value)
		constexpr int kUiMovie = 0x88;           // IMenu::uiMovie
		constexpr int kMovieRoot = 0x18;         // GFx::MovieImpl: the AS3 movie root (checked by its class name)
		constexpr int kCreateObjectSlot = 0x2E;  // MovieRoot vtable slot: CreateObject(out, className, args, count)

		using GetMemberFn = bool(__fastcall*)(void* oi, void* data, const char* name, void* out, bool dobj);
		using SetMemberFn = bool(__fastcall*)(void* oi, void* data, const char* name, const void* value, bool dobj);
		using InvokeFn = bool(__fastcall*)(void* oi, void* data, void* result, const char* name, const void* args, std::size_t count, bool dobj);
		using ReleaseFn = void(__fastcall*)(void* oi, void* value, void* data);
		using SetTextFn = bool(__fastcall*)(void* oi, void* data, const char* text, bool html);
		using CreateObjectFn = void(__fastcall*)(void* root, void* out, const char* className, const void* args, std::uint32_t count);

		GetMemberFn g_get = nullptr;
		SetMemberFn g_set = nullptr;
		InvokeFn    g_invoke = nullptr;
		ReleaseFn   g_release = nullptr;
		SetTextFn   g_setText = nullptr;

		std::atomic<int> g_faults{ 0 };

		// ---- fault handling: the first few faults are logged with where they happened, all of them are counted
		void Describe(const void* a, char* out, int cap)
		{
			HMODULE m = nullptr;
			char path[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(a), &m) && m) GetModuleFileNameA(m, path, MAX_PATH);
			const char* file = std::strrchr(path, '\\');
			std::snprintf(out, cap, "%s+0x%llX", file ? file + 1 : path, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(a) - reinterpret_cast<std::uintptr_t>(m)));
		}

		LONG OnFault(EXCEPTION_POINTERS* ep, const char* what)
		{
			const int n = g_faults.fetch_add(1) + 1;
			if (n <= 6) {
				char where[200];
				Describe(ep->ExceptionRecord->ExceptionAddress, where, sizeof(where));
				const ULONG_PTR target = ep->ExceptionRecord->NumberParameters >= 2 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
				RS_LOG_ERROR("menu movie: %s faulted (code 0x%08lX at %s, address %p)", what, ep->ExceptionRecord->ExceptionCode, where, reinterpret_cast<void*>(target));
			}
			return EXCEPTION_EXECUTE_HANDLER;
		}

		// ---- guarded calls (plain data only: __try cannot sit in a function that has destructors)
		bool GuardedGet(void* oi, void* data, const char* name, Value& out, bool dobj)
		{
			std::memset(&out, 0, sizeof(out));
			__try { return g_get(oi, data, name, &out, dobj); }
			__except (OnFault(GetExceptionInformation(), "GetMember")) { return false; }
		}

		bool GuardedSet(void* oi, void* data, const char* name, const Value& v, bool dobj)
		{
			__try { return g_set(oi, data, name, &v, dobj); }
			__except (OnFault(GetExceptionInformation(), "SetMember")) { return false; }
		}

		bool GuardedInvoke(void* oi, void* data, const char* fn, const Value* args, std::uint32_t count, bool dobj, Value& result)
		{
			std::memset(&result, 0, sizeof(result));
			__try { return g_invoke(oi, data, &result, fn, args, count, dobj); }
			__except (OnFault(GetExceptionInformation(), "Invoke")) { return false; }
		}

		bool GuardedSetText(void* oi, void* data, const char* text)
		{
			__try { return g_setText(oi, data, text, false); }
			__except (OnFault(GetExceptionInformation(), "SetText")) { return false; }
		}

		bool GuardedCreate(void* root, const char* className, Value& out, const Value* args = nullptr, std::uint32_t count = 0)
		{
			std::memset(&out, 0, sizeof(out));
			std::uintptr_t vtable = 0, fn = 0;
			if (!rs::SafeRead(reinterpret_cast<std::uintptr_t>(root), vtable) || !rs::SafeRead(vtable + 8ull * kCreateObjectSlot, fn) || !fn) return false;
			__try { reinterpret_cast<CreateObjectFn>(fn)(root, &out, className, args, count); return true; }
			__except (OnFault(GetExceptionInformation(), "CreateObject")) { return false; }
		}

		bool GuardedRelease(Value& v)
		{
			__try { g_release(v.Interface(), &v, v.Data()); return true; }
			__except (OnFault(GetExceptionInformation(), "ObjectRelease")) { return false; }
		}

		// Gives back what the movie handed out. Only managed objects are released; a string value (never fetched by this layer) would fault in the game.
		void Release(Value& v)
		{
			if (v.Managed() && v.Kind() >= 8 && v.Interface() && v.Data()) GuardedRelease(v);
			std::memset(&v, 0, sizeof(v));
		}

		// the menu's root object: where every path starts
		bool RootOf(void* menu, void*& oi, void*& data, bool& dobj)
		{
			const std::uintptr_t m = reinterpret_cast<std::uintptr_t>(menu);
			std::uintptr_t i = 0, d = 0;
			std::int32_t type = 0;
			if (!rs::SafeRead(m + kMenuObj + 0x10, i) || !rs::SafeRead(m + kMenuObj + 0x18, type) || !rs::SafeRead(m + kMenuObj + 0x20, d) || !i || !d) return false;
			oi = reinterpret_cast<void*>(i);
			data = reinterpret_cast<void*>(d);
			dobj = (type & 0x8F) == 10;
			return true;
		}
	}

	// ---------------------------------------------------------------------------------------------------------------------------------------------------
	Value Value::Bool(bool v)
	{
		Value r{};
		const std::int32_t t = 2;
		std::memcpy(r.b + 0x18, &t, 4);
		r.b[0x20] = v ? 1 : 0;
		return r;
	}

	Value Value::Int(int v)
	{
		Value r{};
		const std::int32_t t = 3;
		std::memcpy(r.b + 0x18, &t, 4);
		std::memcpy(r.b + 0x20, &v, 4);
		return r;
	}

	Value Value::Number(double v)
	{
		Value r{};
		const std::int32_t t = 5;
		std::memcpy(r.b + 0x18, &t, 4);
		std::memcpy(r.b + 0x20, &v, 8);
		return r;
	}

	Value Value::String(const char* s)
	{
		Value r{};
		const std::int32_t t = 6;
		std::memcpy(r.b + 0x18, &t, 4);
		std::memcpy(r.b + 0x20, &s, 8);
		return r;
	}

	bool Init()
	{
		g_get = reinterpret_cast<GetMemberFn>(addr::Resolve(addr::GfxGetMember));
		g_set = reinterpret_cast<SetMemberFn>(addr::Resolve(addr::GfxSetMember));
		g_invoke = reinterpret_cast<InvokeFn>(addr::Resolve(addr::GfxInvoke));
		g_release = reinterpret_cast<ReleaseFn>(addr::Resolve(addr::GfxObjectRelease));
		g_setText = reinterpret_cast<SetTextFn>(addr::Resolve(addr::GfxSetText));
		return g_get && g_set && g_invoke && g_release && g_setText;
	}

	int Faults() { return g_faults.load(std::memory_order_relaxed); }

	void* FindMenu(const char* rttiName)
	{
		// The address of the UI object is resolved once, its pointer is read every call (the object may be rebuilt).
		static std::uintptr_t s_global = 0;
		if (!s_global) s_global = addr::Resolve(addr::UiGlobal);
		std::uintptr_t ui = 0;
		if (!s_global || !addr::ReadPtr(s_global, ui) || !ui) return nullptr;
		std::uintptr_t count = 0, array = 0;
		if (!addr::ReadPtr(ui + 0x430, count) || !addr::ReadPtr(ui + 0x438, array) || !array) return nullptr;
		const unsigned n = static_cast<unsigned>(count & 0xFFFFFFFFu);
		if (n > 32) return nullptr;

		// The RTTI name of a menu is a string walk through the game's metadata; a menu class never changes its vtable, so each class is looked up once:
		// per wanted name the vtable that matched, and the vtables that did not (a few dozen menu classes at most).
		struct Cache { const char* name = nullptr; std::uintptr_t hit = 0; std::uintptr_t miss[48]; int nMiss = 0; };
		static Cache s_cache[4];
		static std::mutex s_cacheLock;   // FindMenu runs on the map thread and the scanner thread
		std::lock_guard<std::mutex> guard(s_cacheLock);
		Cache* c = nullptr;
		for (Cache& e : s_cache) { if (e.name && std::strcmp(e.name, rttiName) == 0) { c = &e; break; } }
		if (!c) for (Cache& e : s_cache) { if (!e.name) { e.name = rttiName; c = &e; break; } }   // rttiName is a string literal at every call site

		for (unsigned i = 0; i < n; ++i) {
			std::uintptr_t menu = 0, vtable = 0;
			if (!addr::ReadPtr(array + 8ull * i, menu) || !menu) continue;
			if (c) {
				if (!addr::ReadPtr(menu, vtable) || !vtable) continue;
				if (vtable == c->hit) return reinterpret_cast<void*>(menu);
				bool known = false;
				for (int m = 0; m < c->nMiss && !known; ++m) known = c->miss[m] == vtable;
				if (known) continue;
			}
			char name[96]{};
			const bool named = addr::RttiNameOf(menu, name, sizeof(name));
			const bool match = named && std::strcmp(name, rttiName) == 0;
			if (c && named) {   // an unreadable name is not remembered
				if (match) c->hit = vtable;
				else if (c->nMiss < 48) c->miss[c->nMiss++] = vtable;
			}
			if (match) return reinterpret_cast<void*>(menu);
		}
		return nullptr;
	}

	// ---------------------------------------------------------------------------------------------------------------------------------------------------
	Ref::~Ref()
	{
		for (int i = 0; i < m_n; ++i) Release(m_held[i]);
	}

	bool Ref::Begin(void* menu)
	{
		for (int i = 0; i < m_n; ++i) Release(m_held[i]);
		m_n = 0;
		return RootOf(menu, m_oi, m_data, m_dobj);
	}

	bool Ref::Resolve(void* menu, const char* path)
	{
		return Begin(menu) && Step(path);
	}

	bool Ref::Step(const char* path)
	{
		while (*path) {
			char part[64];
			std::size_t len = 0;
			while (*path && *path != '.') { if (len + 1 < sizeof(part)) part[len++] = *path; ++path; }
			part[len] = 0;
			if (*path == '.') ++path;
			if (!Advance(part)) return false;
		}
		return true;
	}

	bool Ref::Advance(const char* member)
	{
		if (m_n >= kMaxHeld) return false;
		Value& v = m_held[m_n];   // filled in place, released in place
		if (!GuardedGet(m_oi, m_data, member, v, m_dobj)) return false;
		++m_n;
		if (!v.IsObject()) return false;
		m_oi = v.Interface();
		m_data = v.Data();
		m_dobj = v.Kind() == 10;
		return true;
	}

	// moves to the object the method returns (in place: the result value stays where the game put it)
	bool Ref::Follow(const char* fn, const Value& arg)
	{
		if (m_n >= kMaxHeld) return false;
		Value& r = m_held[m_n];
		if (!GuardedInvoke(m_oi, m_data, fn, &arg, 1, m_dobj, r)) return false;
		if (!r.IsObject()) { Release(r); return false; }
		++m_n;
		m_oi = r.Interface();
		m_data = r.Data();
		m_dobj = r.Kind() == 10;
		return true;
	}

	bool Ref::Child(const char* name) { return Follow("getChildByName", Value::String(name)); }
	bool Ref::Via(const char* fn, const Value& arg) { return Follow(fn, arg); }
	bool Ref::Item(const char* fn, int index) { return Follow(fn, Value::Int(index)); }

	const Value& Ref::Current() const
	{
		return m_held[m_n > 0 ? m_n - 1 : 0];
	}

	double Ref::Num(const char* member, double fallback) const
	{
		Value v;
		if (!GuardedGet(m_oi, m_data, member, v, m_dobj)) return fallback;
		std::uint64_t raw = 0;
		std::memcpy(&raw, v.b + 0x20, 8);
		double r = fallback;
		switch (v.Kind()) {
			case 5: std::memcpy(&r, &raw, 8); break;
			case 3: r = static_cast<std::int32_t>(raw & 0xFFFFFFFFu); break;
			case 4: r = static_cast<std::uint32_t>(raw & 0xFFFFFFFFu); break;
			case 2: r = (raw & 0xFF) ? 1.0 : 0.0; break;
			default: break;
		}
		Release(v);
		return r;
	}

	bool Ref::SetBool(const char* member, bool value) const { return GuardedSet(m_oi, m_data, member, Value::Bool(value), m_dobj); }
	bool Ref::SetNum(const char* member, double value) const { return GuardedSet(m_oi, m_data, member, Value::Number(value), m_dobj); }
	bool Ref::SetInt(const char* member, int value) const { return GuardedSet(m_oi, m_data, member, Value::Int(value), m_dobj); }
	bool Ref::SetString(const char* member, const char* value) const { return GuardedSet(m_oi, m_data, member, Value::String(value), m_dobj); }
	bool Ref::SetText(const char* text) const { return GuardedSetText(m_oi, m_data, text); }

	bool Ref::Call(const char* fn, const Value* args, std::uint32_t count) const
	{
		Value r;
		const bool ok = GuardedInvoke(m_oi, m_data, fn, args, count, m_dobj, r);
		Release(r);
		return ok;
	}

	bool Ref::Bounds(const Value& space, Rect& out) const
	{
		Value r;
		if (!GuardedInvoke(m_oi, m_data, "getBounds", &space, 1, m_dobj, r)) return false;
		bool ok = false;
		if (r.IsObject()) {
			double* fields[4] = { &out.x, &out.y, &out.width, &out.height };
			const char* names[4] = { "x", "y", "width", "height" };
			ok = true;
			for (int i = 0; i < 4 && ok; ++i) {
				Value v;
				ok = GuardedGet(r.Interface(), r.Data(), names[i], v, false) && v.Kind() == 5;
				if (ok) { std::uint64_t raw = 0; std::memcpy(&raw, v.b + 0x20, 8); std::memcpy(fields[i], &raw, 8); }
				Release(v);
			}
		}
		Release(r);
		return ok;
	}

	bool Ref::Call(const char* fn) const { return Call(fn, nullptr, 0); }

	bool Ref::CallInt(const char* fn, int arg) const
	{
		const Value a = Value::Int(arg);
		return Call(fn, &a, 1);
	}

	// ---------------------------------------------------------------------------------------------------------------------------------------------------
	Obj::~Obj() { Release(m_v); }

	bool Obj::Create(void* menu, const char* className) { return Create(menu, className, nullptr, 0); }

	bool Obj::Create(void* menu, const char* className, const Value* args, std::uint32_t count)
	{
		Release(m_v);
		const std::uintptr_t m = reinterpret_cast<std::uintptr_t>(menu);
		std::uintptr_t movie = 0, root = 0;
		if (!rs::SafeRead(m + kUiMovie, movie) || !movie || !rs::SafeRead(movie + kMovieRoot, root) || !root) return false;
		char name[120];
		addr::RttiNameOf(root, name, sizeof(name));
		if (!std::strstr(name, "MovieRoot")) return false;   // not the layout we know: do not call into it
		if (!GuardedCreate(reinterpret_cast<void*>(root), className, m_v, args, count)) return false;
		if (!m_v.IsObject()) { Release(m_v); return false; }
		return true;
	}

	bool Obj::SetBool(const char* member, bool value) const
	{
		return m_v.IsObject() && GuardedSet(m_v.Interface(), m_v.Data(), member, Value::Bool(value), m_v.Kind() == 10);
	}

	bool Obj::SetInt(const char* member, int value) const
	{
		return m_v.IsObject() && GuardedSet(m_v.Interface(), m_v.Data(), member, Value::Int(value), m_v.Kind() == 10);
	}

	bool Obj::SetString(const char* member, const char* value) const
	{
		return m_v.IsObject() && GuardedSet(m_v.Interface(), m_v.Data(), member, Value::String(value), m_v.Kind() == 10);
	}
}
