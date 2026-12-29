#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

// Headset output through OpenXR (Windows, Direct3D 12, native renderer). The rink is a model that
// stands still in the player's room: the renderer draws each match frame once for each eye from
// where the eye is, whatever the game's own camera does. Menus and movies show on a flat screen.
//
// Room space is the headset's LOCAL space in metres: x right, y up, -z ahead.

namespace nhl3on3::vr {

// The vr setting is on and this system can do it.
bool Enabled();

struct EyeView {
  float position[3];
  float orientation[4];                             // quaternion x, y, z, w
  float tan_left, tan_right, tan_up, tan_down;      // of the view's four sides, all positive outward
};

// --- game thread ---

// The rink's directions in game space: up, and the end that starts out farthest from the player.
void SetRink(const float up[3], const float ahead[3]);

// Where the head is, seen from the rink: position in game units along the rink's right, up and
// ahead, the directions it looks and has its top in (same axes), and the way "up" on a stick points
// (right, ahead) for someone standing there. False while the headset does not track.
struct HeadInRink {
  float position[3], ahead[3], up[3];
  float stick_up[2];
};
bool Head(HeadInRink& out);

// Waits for the headset's next frame. False when it is not running (the caller paces itself).
bool HoldFrame();

// Both stick clicks together: a tap puts the rink in front of the player again; while held, the
// right stick raises and lowers it and the left stick changes its size. True: the game gets no input.
bool PadGesture(bool both_sticks_down, float left_y, float right_y);

// --- render thread ---

// Starts OpenXR. ID3D12Device*, ID3D12CommandQueue*.
void Start(void* device, void* queue);

struct Eyes {
  EyeView view[2];
  uint32_t width, height;  // of one eye's picture
};
// The latest eyes; false while the headset does not track.
bool GetEyes(Eyes& out);

// Row-major matrices for column vectors. `game` is the game's world to clip matrix. `view` takes
// that clip space to the eye's, and `cut` holds planes in the game's clip space: what is on the
// negative side of one is not part of the rink.
constexpr int kCuts = 6;
struct EyeTransform {
  float view[4][4];
  float cut[kCuts][4];
};
bool FromGame(const EyeView& eye, const float game[4][4], EyeTransform& out);
// The same for 2D draws (clip space of a flat picture), onto the panel over the far side of the rink.
void FromPanel(const EyeView& eye, EyeTransform& out);
// The score box of that picture, onto one side of the scoreboard that hangs over centre ice. False
// when that side faces away from the eye.
constexpr int kSignSides = 4;
bool FromSign(const EyeView& eye, int side, EyeTransform& out);
// Whether a 2D draw with these bounds in clip space is part of the score box.
bool InScoreBox(float x0, float y0, float x1, float y1);
// The same for positions in the room.
void FromRoom(const EyeView& eye, EyeTransform& out);

// The table under the rink, the scoreboard and the floor, as triangles in the room: position, color, normal.
struct RoomVertex {
  float position[3], color[3], normal[3];
};
constexpr size_t kRoomVertices = 6 * 6 * 10 + 6;
size_t Room(RoomVertex out[kRoomVertices]);

// Held while a frame's commands go to the queue and its pictures are handed over, so that a picture
// and the eye it was drawn from stay together.
std::mutex& QueueMutex();
// ID3D12Resource* in the pixel shader resource state; the caller holds QueueMutex. `eyes` null: a
// flat picture for the screen, in `left`.
void Submit(void* left, void* right, const Eyes* eyes);

}  // namespace nhl3on3::vr
