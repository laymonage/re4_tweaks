#pragma once
#include <cstdint>
#include <d3d9.h>
#include <openxr/openxr.h>

// Owns the headset. A separate thread submits frames at the headset's own rate, always showing the newest images the game
// has finished, with the pose they were drawn for. The runtime corrects for head movement since then, so loading screens
// and slow frames don't freeze the view.
namespace re4t::vr
{
	// One rendered view of the world. Distances are in metres.
	struct View
	{
		XrPosef head;     // midway between the eyes; both eyes are drawn with this orientation
		float eyeX[2];    // sideways offset of each eye from the head
		XrFovf fov[2];
		float gameFov = 0; // the game's own vertical field of view in degrees
	};

	// Call from the render thread between frames; the images get the size of its current target.
	// simulated: no headset, a slowly turning fake head instead (for tests)
	void StartSession(IDirect3DDevice9* device, bool simulated);
	bool IsSessionRunning();

	// Predicts where the head will be when the frame being recorded now is shown
	bool LocateView(View& view);

	// The motion controllers at the same moment. Not tracked when there are none.
	void LocateHands(struct Hand (&hands)[2]);

	// True once after the player has recentred with the headset's own button, which moves the origin of all poses
	bool TakeRecentred();

	// Copy a finished image for the headset. Render thread only.
	void SubmitEye(int eye, IDirect3DSurface9* image, const View& view); // left (0), then right (1)
	// Shown on a virtual screen: the middle part of the image, visibleHeight (0..1) tall, at the given width / height
	void SubmitScreen(IDirect3DSurface9* image, float visibleHeight, float aspect);
}
