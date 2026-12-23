// screenspace_wind.h: X-Ray Native Realistic: wind in grass and trees, for the vertex shaders of every installed set (the
// name and the functions are what they include and call).
// Wind is not a sway of its own in every plant: gusts some tens of metres long travel over the land at the speed of the
// wind and whatever they reach bends, stays bent while they last and swings back. Slow for a trunk, quicker for a branch,
// quickest for a leaf. Everything is a smooth function of the place, so nothing comes off what it grows on.
#ifndef SSFX_WIND_LOADED
#define SSFX_WIND_LOADED

uniform float4 wind_params;         // x: direction, from z to x, y: speed (100 = 1 m/s)
uniform float4 ssfx_wsetup_grass;   // the player's: x speed of the motion, y unrest, z bending, w waves
uniform float4 ssfx_wsetup_trees;   // the player's: x speed of branches, y of trunks, z bending, w least wind
uniform float4 ssfx_wind_anim;      // xy: the way the wind has made / 10 m, w: seconds
uniform float4 ssfx_wind_anim_prev; // the same in the last frame

struct wind_setup
{
	float2 direction;
	float speed; // 0 calm .. 1 storm
	float sqrt_speed;
	float trees_animspeed;
	float trees_trunk_animspeed;
	float trees_bend;
	float grass_animspeed;
	float grass_turbulence;
	float grass_push;
	float grass_wave;
};

wind_setup ssfx_wind_setup()
{
	wind_setup W;
	W.direction = float2(sin(wind_params.x), cos(wind_params.x));
	W.speed = max(ssfx_wsetup_trees.w * 0.5f, saturate(wind_params.y * 0.001f));
	W.sqrt_speed = sqrt(W.speed);
	W.trees_animspeed = ssfx_wsetup_trees.x / 11.0f;
	W.trees_trunk_animspeed = ssfx_wsetup_trees.y / 0.15f;
	W.trees_bend = ssfx_wsetup_trees.z / 0.5f;
	W.grass_animspeed = ssfx_wsetup_grass.x / 9.5f;
	W.grass_turbulence = ssfx_wsetup_grass.y / 1.4f;
	W.grass_push = ssfx_wsetup_grass.z / 1.5f;
	W.grass_wave = ssfx_wsetup_grass.w / 0.4f;
	return W;
}

float xrn_wind_hash(float2 p)
{
	float3 q = frac(p.xyx * float3(0.1031f, 0.1030f, 0.0973f));
	q += dot(q, q.yzx + 33.33f);
	return frac((q.x + q.y) * q.z);
}

float xrn_wind_noise(float2 p)
{
	float2 i = floor(p), f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	return lerp(lerp(xrn_wind_hash(i), xrn_wind_hash(i + float2(1, 0)), f.x),
	            lerp(xrn_wind_hash(i + float2(0, 1)), xrn_wind_hash(i + float2(1, 1)), f.x), f.y);
}

// 0 lull .. 1 gust over this place now
float xrn_gust(float2 at, float4 anim, float size)
{
	float2 p = (at - anim.xy * 10.0f) / size;
	float g = 0.7f * xrn_wind_noise(p) + 0.3f * xrn_wind_noise(p * 2.7f + 5.3f);
	return smoothstep(0.25f, 0.8f, g);
}

#ifdef SSFX_WIND_ISGRASS

// H: height over the root, metres
float3 ssfx_wind_grass(float3 pos, float H, wind_setup W, bool prev)
{
	float4 anim = prev ? ssfx_wind_anim_prev : ssfx_wind_anim;
	float t = anim.w * W.grass_animspeed;
	float gust = lerp(0.5f, xrn_gust(pos.xz, anim, 9.0f), saturate(W.grass_wave));
	// angle of the blade: it leans with the gust and trembles about that
	float lean = W.sqrt_speed * W.grass_push * (0.12f + 0.75f * gust * W.sqrt_speed);
	float phase = dot(pos.xz, float2(2.3f, 3.1f));
	float2 shake = float2(sin(t * 5.1f + phase), sin(t * 6.7f + phase * 1.7f + 1.3f));
	float2 bend = W.direction * lean + shake * (0.09f * W.grass_turbulence * W.sqrt_speed * (0.35f + 0.65f * gust));
	// a blade bends more towards its tip and does not grow longer
	float b = length(bend), kept = min(b, 0.95f);
	float up = saturate(H * 2.5f);
	bend *= kept / max(b, 1e-4f) * up;
	return float3(bend.x, sqrt(1.0f - kept * kept * up * up) - 1.0f, bend.y) * max(H, 0.0f);
}

#else

// xy: how far the trunk is off at this height, along x and z, z: strength of the gust
float3 ssfx_wind_tree_trunk(float3 pos, float Tree_H, wind_setup W, bool prev)
{
	float4 anim = prev ? ssfx_wind_anim_prev : ssfx_wind_anim;
	float gust = xrn_gust(pos.xz, anim, 45.0f); // longer than a crown is wide
	float h = max(Tree_H, 0.0f) / 12.0f;
	float swing = sin(anim.w * 1.5f * W.trees_trunk_animspeed + dot(pos.xz, float2(0.021f, 0.017f)));
	// a storm leans on a tree much harder than a breeze: the top of a young one goes a metre off
	float off = (0.45f * W.speed + 1.3f * W.speed * W.speed * W.speed) * W.trees_bend * min(h * h, 4.0f) * (0.25f + 0.75f * gust + 0.2f * swing);
	return float3(W.direction * off, gust);
}

float3 ssfx_wind_tree_branches(float3 pos, float Tree_H, float tc_y, wind_setup W, bool prev)
{
	float4 anim = prev ? ssfx_wind_anim_prev : ssfx_wind_anim;
	float3 trunk = ssfx_wind_tree_trunk(pos, Tree_H, W, prev);
	float t = anim.w * W.trees_animspeed;
	float on = saturate(Tree_H * 0.4f) * W.sqrt_speed;
	// boughs a metre or two apart move on their own
	float3 q = pos * 0.9f;
	float3 bough = float3(sin(t * 2.1f + q.x + q.y * 1.3f), 0.6f * sin(t * 2.7f + q.z * 1.2f + q.x), sin(t * 1.9f + q.z - q.y * 1.1f));
	// leaves tremble in the gust
	float3 l = pos * 9.0f;
	float3 leaf = float3(sin(t * 9.0f + l.x + l.y), sin(t * 11.0f + l.y + l.z), sin(t * 10.0f + l.z - l.x));
	float lively = 0.3f + 0.7f * trunk.z;
	float rough = 1.0f + 2.0f * W.speed * W.speed * W.speed;
	return float3(trunk.x, 0.0f, trunk.y) + (bough * (0.055f * rough) + leaf * 0.011f) * (on * lively * W.trees_bend);
}

#endif
#endif
