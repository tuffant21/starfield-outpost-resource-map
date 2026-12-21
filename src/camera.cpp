// Heading of the game's live camera, for the mini map.
//
// The game has one camera object that is used in every view (first person, third person, vehicles, ships). It is reached without any search:
//   PlayerCamera singleton (Address Library id, a global that holds the pointer)
//     -> cameraRoot (an NiNode, +0x08)
//       -> a child that is an NiCamera (found by its RTTI vtable)
//         -> world transform (+0x80): three rotation rows, the first one is the view direction.
// The NiNode child list is located structurally (the first pointer array whose entries point back to the node as their parent), because its offset
// is not reliably documented for this game version. The camera is cached and re-checked every call (vtable and parent), so a rebuilt scene graph
// after a load is picked up by itself. Everything is read with guarded reads; any failing step returns false and the caller falls back to the
// player's body heading. Called from the render thread only.
#include "camera.h"
#include "addr.h"
#include "offsets.h"
#include "log.h"

#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rs
{
	namespace
	{
		struct Xf { float r0[3], r1[3], r2[3], t[3]; };

		constexpr int kMaxNodes = 64;   // upper bound for the walk below the camera root

		bool           g_setup = false;
		std::uintptr_t g_slot = 0;      // address of the PlayerCamera pointer
		std::uintptr_t g_vt = 0;        // NiCamera vtable
		std::uintptr_t g_cam = 0;       // cached NiCamera
		std::uintptr_t g_camParent = 0; // the node the camera hangs from (it may sit below the root, so this is not always the root)
		std::uintptr_t g_camRoot = 0;   // the camera root it was found under
		std::uintptr_t g_loggedCam = 0; // last camera announced in the log
		int            g_childOff = -1; // offset of the child pointer array inside an NiNode, once found
		bool           g_failLogged = false;
		DWORD          g_nextFind = 0;

		bool ReadXf(std::uintptr_t cam, Xf& x)
		{
			__try {
				float b[16];
				std::memcpy(b, reinterpret_cast<const void*>(cam + off::kNiWorldTransform), sizeof(b));   // 3 rotation rows then the translation, 16 bytes each
				std::memcpy(x.r0, b + 0, 12); std::memcpy(x.r1, b + 4, 12); std::memcpy(x.r2, b + 8, 12); std::memcpy(x.t, b + 12, 12);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
		}
		inline float Len(const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
		bool Sane(const Xf& x)
		{
			for (const float* v : { x.r0, x.r1, x.r2, x.t }) for (int i = 0; i < 3; ++i) if (!std::isfinite(v[i])) return false;
			return std::fabs(Len(x.r0) - 1.f) <= 0.03f && std::fabs(Len(x.r1) - 1.f) <= 0.03f && std::fabs(Len(x.r2) - 1.f) <= 0.03f;
		}

		bool Plausible(std::uintptr_t p) { return p > 0x10000 && p < 0x00007FFFFFFE0000ull && (p & 7) == 0; }

		// The children of a node: a pointer array plus a Gamebryo array header ({u16 capacity, u16 size, u16 element size, u16 grow by}) right behind it.
		// `off` is where that pair sits inside the node. Accepted when the size is sane and the first non-null entries name `node` as their parent.
		struct Kids { std::uintptr_t data = 0; int n = 0; };

		bool ReadKids(std::uintptr_t node, int off, Kids& k)
		{
			std::uintptr_t data = 0, hdr = 0;
			if (!addr::ReadPtr(node + off, data) || !Plausible(data) || !addr::ReadPtr(node + off + 8, hdr)) return false;
			const int capacity = static_cast<int>(hdr & 0xFFFF), size = static_cast<int>((hdr >> 16) & 0xFFFF);
			if (size < 1 || size > capacity || capacity > 256) return false;
			int seen = 0;
			for (int i = 0; i < size && seen < 2; ++i) {
				std::uintptr_t e = 0, parent = 0;
				if (!addr::ReadPtr(data + 8u * i, e)) return false;
				if (!e) continue;
				if (!Plausible(e) || !addr::ReadPtr(e + off::kNiParent, parent) || parent != node) return false;
				++seen;
			}
			if (!seen) return false;
			k.data = data; k.n = size < kMaxNodes ? size : kMaxNodes;
			return true;
		}

		// The children of a node; the offset of the array inside the node is searched for once (and logged), then reused.
		bool ChildrenOf(std::uintptr_t node, Kids& k)
		{
			if (g_childOff >= 0) return ReadKids(node, g_childOff, k);
			for (int o = 0x100; o <= 0x200; o += 8) {
				if (!ReadKids(node, o, k)) continue;
				g_childOff = o;
				RS_LOG_DEBUG("camera: child array of a scene node found at +0x%X", o);
				return true;
			}
			return false;
		}

		// Breadth-first walk below `root` (at most kMaxNodes nodes, three levels) for an object with the NiCamera vtable.
		std::uintptr_t FindCamera(std::uintptr_t root, std::uintptr_t& foundParent)
		{
			std::uintptr_t queue[kMaxNodes];
			int depth[kMaxNodes];
			int head = 0, tail = 0;
			queue[tail] = root; depth[tail++] = 0;
			while (head < tail) {
				const std::uintptr_t node = queue[head];
				const int d = depth[head++];
				Kids k;
				if (!ChildrenOf(node, k)) continue;
				for (int i = 0; i < k.n; ++i) {
					std::uintptr_t c = 0, vt = 0, parent = 0;
					if (!addr::ReadPtr(k.data + 8u * i, c) || !c) continue;
					if (!Plausible(c) || !addr::ReadPtr(c + off::kNiParent, parent) || parent != node) continue;
					if (addr::ReadPtr(c, vt) && vt == g_vt) { foundParent = node; return c; }
					if (d < 2 && tail < kMaxNodes) { queue[tail] = c; depth[tail++] = d + 1; }
				}
			}
			return 0;
		}

		// The camera is accepted while the root is unchanged and the camera still has its vtable and the parent it was found under. (Comparing the parent
		// with the root itself would fail for a camera found one or two levels down, forcing a search and a log line every 250 ms.)
		bool CameraStillValid(std::uintptr_t cam, std::uintptr_t root)
		{
			std::uintptr_t vt = 0, parent = 0;
			return cam && root == g_camRoot && addr::ReadPtr(cam, vt) && vt == g_vt && addr::ReadPtr(cam + off::kNiParent, parent) && parent == g_camParent;
		}

		void Setup()
		{
			g_setup = true;
			g_slot = addr::Resolve(addr::PlayerCamera);
			g_vt = addr::FindVtableByRtti(".?AVNiCamera@@");
			if (!g_slot) RS_LOG_WARN("camera: PlayerCamera singleton not found - the mini map follows the player's heading");
			else if (!g_vt) RS_LOG_WARN("camera: NiCamera class not found - the mini map follows the player's heading");
		}
	}

	bool GetCameraYaw(float* yawRad)
	{
		if (!g_setup) Setup();
		if (!g_slot || !g_vt) return false;

		std::uintptr_t pc = 0, root = 0;
		if (!addr::ReadPtr(g_slot, pc) || !Plausible(pc) || !addr::ReadPtr(pc + off::kCameraRoot, root) || !Plausible(root)) return false;   // no game loaded yet

		if (!CameraStillValid(g_cam, root)) {
			g_cam = 0;
			const DWORD now = GetTickCount();
			if (now - g_nextFind < 250) return false;   // a failed search is retried at most four times a second
			g_nextFind = now;
			std::uintptr_t parent = 0;
			g_cam = FindCamera(root, parent);
			if (g_cam) {
				g_camParent = parent; g_camRoot = root;
				if (g_cam != g_loggedCam) {   // a flapping camera is announced once, not on every re-find
					g_loggedCam = g_cam;
					char pcName[96], rootName[96];
					addr::RttiNameOf(pc, pcName, sizeof(pcName)); addr::RttiNameOf(root, rootName, sizeof(rootName));
					RS_LOG_INFO("camera: NiCamera %p under %s %p (player camera %s %p)", reinterpret_cast<void*>(g_cam), rootName, reinterpret_cast<void*>(root), pcName, reinterpret_cast<void*>(pc));
				}
				g_failLogged = false;
			} else {
					if (!g_failLogged) {
						g_failLogged = true;
						char rootName[96];
						addr::RttiNameOf(root, rootName, sizeof(rootName));
						RS_LOG_WARN("camera: no NiCamera found under the camera root %p (%s, child array offset %d) - the mini map follows the player's heading", reinterpret_cast<void*>(root), rootName, g_childOff);
					}
				return false;
			}
		}

		Xf x;
		if (!ReadXf(g_cam, x) || !Sane(x)) return false;
		const float h = std::hypot(x.r0[0], x.r0[1]);
		if (h < 0.05f) return false;   // looking straight up or down: heading undefined
		*yawRad = std::atan2(x.r0[0], x.r0[1]);
		return true;
	}
}
