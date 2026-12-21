#pragma once
// Guarded access to the game's Scaleform GFx movies (the menus are ActionScript 3 movies).
//
// Rules this layer exists to enforce (each one was learned from a crash, see .ai/NOTES.md "Menu movies"):
//   * A managed value (an object the movie hands out) is tracked by the movie through its ADDRESS. It is therefore filled in place, used in place and released
//     in place, and never copied or moved. Ref and Obj below own their values and are neither copyable nor movable.
//   * Every call into the movie is wrapped so that a fault cannot take the game down. Faults are counted; the callers stop using the movies after a few.
//   * Strings are never read back (releasing a string value through the object interface faults inside the game), only written.
//   * All of it runs on the game's own threads, one at a time (the callers hold a lock): the movies are not thread safe.
#include <cstdint>
#include <cstring>

namespace rs::gfx
{
	// GFx::Value as the game lays it out (0x30 bytes): the object interface at +0x10, the type at +0x18, the payload at +0x20.
	struct Value
	{
		std::uint8_t b[0x30];

		std::int32_t RawType() const { std::int32_t t; std::memcpy(&t, b + 0x18, 4); return t; }
		int          Kind() const { return RawType() & 0x8F; }          // 2 bool, 3 int, 4 uint, 5 number, 6 string, 8 object, 9 array, 10 display object
		bool         Managed() const { return (RawType() & 0x40) != 0; }
		void*        Interface() const { void* p; std::memcpy(&p, b + 0x10, 8); return p; }
		void*        Data() const { void* p; std::memcpy(&p, b + 0x20, 8); return p; }
		bool         IsObject() const { return Kind() >= 8 && Interface() && Data(); }

		// plain (unmanaged) values for arguments; a string value only points at the caller's characters
		static Value Bool(bool v);
		static Value Int(int v);
		static Value Number(double v);
		static Value String(const char* s);
	};
	static_assert(sizeof(Value) == 0x30, "the game's value layout");

	// Resolves the game's functions (Address Library). False when one is missing.
	bool Init();

	// Guarded calls that faulted so far. A handful means the movie is in a state we do not understand: stop using it.
	int Faults();

	// The open menu whose class (RTTI name) is this, or null. The game keeps its open menus in an array in the UI object.
	void* FindMenu(const char* rttiName);

	// An object inside a menu's movie, found by a dotted path from the menu's root object (or its child by name). Holds every value it passed through, in place, and
	// releases them when it goes out of scope.
	class Ref
	{
		public:
		Ref() = default;
		~Ref();
		Ref(const Ref&) = delete;
		Ref& operator=(const Ref&) = delete;

		bool Resolve(void* menu, const char* path);   // the root object, then the path
		bool Step(const char* path);                  // continue from the current object
		bool Child(const char* name);                 // continue to the display-list child with this name (getChildByName); false when there is none
		bool Via(const char* fn, const Value& arg);   // continue to the object a method returns for this argument (for example localToGlobal(point) -> a point)
		bool Item(const char* fn, int index);         // continue to the object a method returns for this index (for example a manager's GetButtonByIndex)
		const Value& Current() const;                 // the object we are on (read only: it may be passed as an argument)

		double Num(const char* member, double fallback) const;
		bool SetBool(const char* member, bool value) const;
		bool SetInt(const char* member, int value) const;
		bool SetNum(const char* member, double value) const;
		bool SetString(const char* member, const char* value) const;
		bool SetText(const char* text) const;         // a text field's text
		bool Call(const char* fn) const;
		struct Rect { double x = 0, y = 0, width = 0, height = 0; };
		bool Bounds(const Value& space, Rect& out) const;   // getBounds(space): where this object is, in the coordinates of another one
		bool Call(const char* fn, const Value* args, std::uint32_t count) const;   // args are read by the game, never changed: copies are fine
		bool CallInt(const char* fn, int arg) const;

		private:
		bool Begin(void* menu);
		bool Advance(const char* member);
		bool Follow(const char* fn, const Value& arg);
		static constexpr int kMaxHeld = 10;
		void* m_oi = nullptr;
		void* m_data = nullptr;
		bool m_dobj = false;
		int m_n = 0;
		Value m_held[kMaxHeld];
	};

	// A new object made by the movie (a button clip, a button data object) from a class name; released when it goes out of scope.
	class Obj
	{
		public:
		Obj() = default;
		~Obj();
		Obj(const Obj&) = delete;
		Obj& operator=(const Obj&) = delete;

		bool Create(void* menu, const char* className);
		bool Create(void* menu, const char* className, const Value* args, std::uint32_t count);   // with constructor arguments (read by the game, never changed: copies are fine)
		const Value& Get() const { return m_v; }
		bool SetBool(const char* member, bool value) const;
		bool SetInt(const char* member, int value) const;
		bool SetString(const char* member, const char* value) const;

		private:
		Value m_v{};
	};
}
