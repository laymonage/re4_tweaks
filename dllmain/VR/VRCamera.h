#pragma once
#include <cstdint>
#include "XRSession.h"

// Puts the player's head into the game's camera, so culling, lights and effects all work from where the player looks.
namespace re4t::vr
{
	constexpr float UnitsPerMetre = 1000.0f;

	bool InitCamera();

	// The view a recorded projection matrix belongs to, or nullptr if it isn't the main camera's.
	const View* FindView(const float mtx[4][4]);
}
