#pragma once

namespace XRay::Engine
{
	void PreRenderThread();
    void PreRenderPostTransformsThread();
	void CalculateBonesThread();
	void GameThread();
	// The frame the game thread was started for (device.cpp, before it runs) and a wait until its body is done
	// (the Lua GC steps it leaves running are not waited for). r__true_pip: the scope pass waits before it gives
	// the main view the next dwFrame, so the game thread never sees dwFrame change in the middle of its frame.
	void GameThreadStarting(u32 frame);
	void WaitGameThreadBody();
}
