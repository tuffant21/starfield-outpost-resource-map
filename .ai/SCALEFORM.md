# Scaleform menu code: read this before touching `src/scaleform.*` or `src/menuui.cpp`

This mod puts buttons into the game's own menus by calling into their Scaleform GFx (ActionScript 3) movies from C++. That is the most dangerous code in the project:
a mistake does not fail cleanly, it corrupts memory and the game crashes seconds later in unrelated code. Getting it right took many crashes. Everything learned is here.

## The rules (each one comes from a real crash)

1. **Never copy, move or let go out of scope a managed value that the game has filled in.** A `GFx::Value` that holds an object (type flag `0x40`) is tracked by the movie
   *through its address*. If the address dies (a local variable returns, a `std::vector` reallocates, a value is `memcpy`'d into a container and the original is dropped)
   the movie later writes through the stale address into whatever lives there now.
   Fill the value **in place** (the output of `GetMember` / `Invoke` / `CreateObject` goes straight into its final slot), use it in place, release it in place (`ObjectRelease`).
   `gfx::Ref` and `gfx::Obj` do this and are neither copyable nor movable. Copies of a value are fine **only** as read-only arguments to a call (`AddButtonWithData(clip, data)`).
2. **Never read a string out of a movie.** Fetching a string member and releasing it through the object interface faults inside the game (`Starfield.exe+0x335250E`, address `0xFFFF...`).
   Strings are only ever *written* (`SetText`, `SetMember`). Track what was written ourselves (see `CapsSignature`) instead of reading text back to compare.
3. **One thread at a time, on the game's own threads.** The movies are not thread safe. `menuui.cpp` runs the map work from the Surface Map state update and the scanner work from
   the scanner's own per-frame function, both under `g_lock` (`try_lock`: skip the frame if the other is busy). Never call into a movie from the Present / render hook.
4. **Wrap every call into the game in `__try`** and count the faults (`gfx::Faults()`); after 3 the features stop for the session and log one line. A caught fault inside the game's
   release function can still leave its state damaged, so "caught" does not mean "harmless".
5. **Do not touch a movie that is not built or is going away.** `Resolve` failing (a path that does not exist yet) is the normal "not ready" signal. Stay out of the scanner once a map menu
   exists (the map opens over it).
6. **Keep the managed value count small.** `Ref` holds at most 10 values (a path of up to 10 members). A longer path fails cleanly instead of overflowing.

## How crashes looked, and what they were

| Symptom | What it was |
|---|---|
| Fault in our `Ref::Step` writing through a null `std::vector` end pointer (`AddHintButton`) | the vector held copies of managed values: stale addresses overwrote it |
| `0xC0000409` (stack cookie) inside `Ref::Step`, right after a managed value was fetched | same cause: the movie wrote through the address of a dead stack local; the cookie is next to it |
| Instruction pointer inside the **stack** (`rip = rsp + small`), game crashes a moment after a menu change | same: a return address was overwritten |
| Bursts of 10-14 access violations in `Starfield.exe+0x335250E / 0x33524EE / 0x3352519` (ObjectRelease) at `GuardedRelease` | releasing copied values (the movie walked a list with stale entries) and, separately, releasing a string value |
| Buttons stop appearing for the rest of the session | the fault counter reached the limit: look for `faulted repeatedly` in the log |
| Many faults inside our own DLL at one fixed offset (`+0x2A...`) | unrelated: a guarded probe in the planet scan (`RdF`), not menu code |

Things that were tried and were **not** the cause (do not repeat them): enlarging the value buffers to 0x80 / 0x400 bytes (it only moved the damage); calling from the render thread vs. the
game's thread (the same fault happened on both); skipping string releases (made it worse); delays after menu open (hid it, did not fix it).

## Debugging a crash (what worked)

* The log (`Documents\My Games\Starfield\SFSE\Logs\OutpostResourceMap.log`) shows `menu movie: <call> faulted (...)` for the first 6 guarded faults. A crash that kills the game
  leaves nothing in the log; use **Event Viewer > Windows Logs > Application > "Application Error"**: exception code, faulting module and offset. `0xC0000409` is a
  stack-cookie failure (a local was overwritten), `0xC0000005` an access violation.
* Crash dumps are in `%LOCALAPPDATA%\CrashDumps\Starfield.exe.<pid>.dmp` (about 60 MB). `.ai/tools/minidump-stack.js` prints the exception and the return addresses on the crashing
  thread's stack; with a linker map of the same source (`_LINK_=/MAP` while building, `build-dev\Release\OutpostResourceMapCore.map`) it names our functions. No debugger needed.
* The hot-reload stub keeps the crashed core in `%TEMP%\OutpostResourceMapDev`. Rebuilding unchanged source reproduces the same layout, so the map can be made afterwards.
* Never trust a first hypothesis about the corruption: "the buffer is too small", "wrong thread" and "strings" were each plausible and each wrong. Read the stack and look at what
  is *next to* the damaged object.

## How the pieces were found (so they can be found again for another game version)

* `IMenu` (CommonLibSF): `menuObj` (`GFx::Value`, the movie's root object) at +0x58, `uiMovie` at +0x88; the AS3 movie root is at +0x18 of the movie object (found by its RTTI name containing
  `MovieRoot`). `CreateObject(out, className, args, count)` is vtable slot 0x2E of the movie root. `GFx::Value` is 0x30 bytes (object interface +0x10, type +0x18, payload +0x20).
* `GFx::Value::ObjectInterface` functions by Address Library ID: ObjectRelease 169746, HasMember 169747, GetMember 169748, SetMember 169749, Invoke 169750, VisitMembers 169753,
  SetText 169782, AttachMovie 169785. Convention: member function, `this` = the value's object interface, then `(data, ...)` (see the typedefs in `scaleform.cpp`).
* The menu list: UI object global (ID 937580): count at +0x430, array at +0x438; menu class by RTTI name.
* **Finding a per-frame hook without symbols:** hook many virtual slots of a menu and of its movie with a generic 4-argument pass-through detour that counts calls per two seconds and records
  the thread; leave the menu open and idle; the slots that run ~70 times a second (the frame rate) are per-frame. For the scanner (`MonocleMenu`) vtable slot 9 is one. The message handler
  (slot 8) and the input filter only run on events, which is why a first version only added buttons when the mouse moved.
* **The ActionScript** is read from the menu's SWF in `Starfield - Interface.ba2` (a read-only BA2 reader and an ABC string dumper were enough to learn class and member names; not shipped).
  Names that matter: scanner `monoclemenu.swf`, class `MonocleButtonBar` (`ButtonBar_mc`, six `BasicButton` clips, `MyButtonManager.NumButtons`, `AddButtonWithData`, `RefreshButtons`,
  `UpdateButtonData`); map `StarMapMenu` (`ButtonHintBar_mc`, `SurfaceMap_mc.PlanetData_mc.Scan_mc.HoldButton_mc`).
* **The scanner rebuilds its bar** (`UpdateButtonData`: clear, then add its own six) whenever what you look at changes, which drops our buttons from the button manager. The manager's
  `NumButtons` differs from what we left, so we register again. The bar's class is sealed: no extra members can be set on it, our clips are found by instance name (`getChildByName`).

## Layout of the code

* `src/scaleform.h/.cpp`: the guarded layer (`Value`, `Ref`, `Obj`, `FindMenu`, fault counting). No feature code.
* `src/menuui.cpp`: the Surface Map button (hold state machine, click filter, hint bar entry) and the scanner buttons (registration, key-caps), plus the three hooks
  (map input filter, scanner per-frame function, and the entry point `MenuUiMapFrame` called from the Surface Map state update).
* Game-facing text and measured frame numbers of the hold animation are in `.ai/NOTES.md`, section "Menu movies".

## Checklist before shipping a change here

1. No managed `Value` is copied, stored in a container, returned by value or moved. No `Value` outlives the call frame that owns its `Ref` / `Obj`.
2. No string is read. No new call from the render thread.
3. Every new call into the game goes through a guard in `scaleform.cpp`.
4. Tested in the game: scanner open/close quickly (the F key several times), scanner then the Surface Map (G) then back, the map from normal play, switching planets, reloading a save, controller and
   mouse. Check the log for `menu movie:` and `faulted repeatedly` lines and Event Viewer for `Application Error`.

## Making a button we create look and behave like the game's own (hint bars)

A clip made with `CreateObject("BasicButton")` is registered with the bar (`AddButtonWithData`), but it is only half a hint button. What was missing, measured on the game's DATABASE / MISSIONS buttons:

* **Texts are reset by the game** whenever it refreshes a panel or bar, and cannot be read back: write the labels and key caps again every 250 ms (`kTextRefreshMs`) and when the bindings or input device change.
* **The gray hover background is not ours for free.** The bar sets `IsMouseOver` on every registered clip, and the game's buttons answer by fading `ButtonBackground_mc` to alpha 0.6. Ours does not, so `UpdateHover` does it.
  The background is also the symbol's default (100 x 25 at a fixed place): `FitBackground` sizes and places it from `getBounds` of our label and the visible key cap
  (left = label - 2.0, right = cap + 1.9, top = cap - 2.0, height 40). `width` / `height` set on a clip are scales: always move it by the *bounds* afterwards, not by guessing its x/y.
  The game's own `RealignClips` / `SetBackgroundSize` do nothing for such a clip.
* **Never reuse the game's spare slots** (for example the map's hidden `ZoomIn` button): they carry the game's own behaviour (it flashes when the mouse wheel zooms).
* **A reload must not register twice.** Each of our clips carries a marker in `tabIndex` (7700 + hint number); before registering, the manager's list (`GetButtonByIndex`) is searched for them.
  Every extra registration takes room on the bar and pushes the other buttons along.
* **Measure, do not guess.** The way to learn the game's rules was a temporary probe that logged member values and `getBounds` of the game's button and ours side by side, run once in the game, then removed.
* **Give every button we add a valid event list.** The bar's event loop calls `HandleUserEvent` on each button in list order; data without `UserEvents` throws and stops the loop for the buttons behind it (the scanner could not be closed). See `.ai/NOTES.md`, "Order on the bars".
* **Set key caps through the cap clip's `SetText`**, not the inner text field: only the clip sizes its key box. See `.ai/NOTES.md`, "Key caps".

## The planet map and the Surface Map share one hint bar
`StarMap::StarMapMenu` is both screens, and `ButtonHintBar_mc.HintBar_mc` is one bar for both. The game empties its button list when the screen changes, but the clips we added stay on the bar as display objects, still visible, so the Surface Map's own hints
(BIOMES and LAT/LON, since removed) showed on the planet map. What keeps the bar right:
* `ServiceBar` is given a `BarSpec` per screen (`kMapBar` for the Surface Map, `kPlanetBar` for the planet map) and starts afresh when the spec differs from the one its state was made for (the two masks are equal, but the caps are not), so the next frame re-registers.
* Hints the screen does not want are hidden (`HideUnwantedHints`: `visible = false`) and, when they are still in the manager's list, left out when the list is composed again (`ComposeOrder`); wanted ones are made visible again when registered.
* The planet map has no per-frame function of its own that we hook: the map menu's vtable slot 9 is the **same function** as the scanner's (`HookScannerTick` sees both menus; it tells them apart by vtable). If a game version makes it a different function, `InstallMenuUi` hooks it separately (`HookMapTick`).
* A click on our hint on the planet map is refused in the input filter only while the mouse is over our hint (`g_mapHover`), so the game's own buttons, among them its Resources button, keep working. The controller button works with the Tab menu open beneath the planet map: do not require "no menu over the map" there.
