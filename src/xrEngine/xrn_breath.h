#pragma once
// Air temperature, and breath in cold air, for the realistic shader set (Environment.cpp)
struct xrn_puff
{
	Fvector position, velocity; // where and how it left the mouth
	float strength;
	float born; // Device.fTimeGlobal
};
constexpr u32 xrn_puff_count = 64;
extern ENGINE_API xrn_puff g_xrn_puffs[xrn_puff_count];

ENGINE_API void xrn_breathe(u32 who, const Fvector& mouth, const Fvector& direction);
ENGINE_API float xrn_air_temperature();
// how much the ground has cooled under the open sky: grows after nine in the evening, most at sunrise, gone by ten; 0..1
ENGINE_API float xrn_night_cooling();

// steps of people and mutants for the realistic shader set: prints in soft ground, rings on water
struct xrn_footstep
{
	Fvector position;
	Fvector2 ahead; // x, z, unit length
	float soft;     // depth of the print 0..1, 0: none
	float ring;     // height of the wave it makes on water 0..1
	float born;     // Device.fTimeGlobal
	bool paw;
};
constexpr u32 xrn_step_count = 512;
extern ENGINE_API xrn_footstep g_xrn_steps[xrn_step_count];
extern ENGINE_API u32 g_xrn_step_next; // counts on, the last one is at (next - 1) % count
ENGINE_API void xrn_step(const Fvector& foot, const Fvector& ahead, const char* ground, bool liquid, bool paw);
ENGINE_API void xrn_steps_forget();
