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
	};

	// Call from the render thread between frames; the images get the size of its current target.
	// simulated: no headset, a slowly turning fake head instead (for tests)
	void StartSession(IDirect3DDevice9* device, bool simulated);
	bool IsSessionRunning();

	// Predicts where the head will be when the frame being recorded now is shown
	bool LocateView(View& view);

	// Copy a finished image for the headset. Render thread only.
	void SubmitEye(int eye, IDirect3DSurface9* image, const View& view); // left (0), then right (1)
	void SubmitScreen(IDirect3DSurface9* image, float visibleHeight);    // on a virtual screen; visibleHeight is 0..1
}
