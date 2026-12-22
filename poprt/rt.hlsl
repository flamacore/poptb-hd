// poprt ray tracing (DXR 1.1 inline ray queries). The scene is the frame's own triangles in view space (landscape,
// models, the sea, people as cards turned to the sun with an alpha mask from their sprite), traced from the game's
// G-buffer: sun shadows over the whole view, ambient occlusion, one bounce of sunlight, reflections on the water.
// History is reprojected with the game's motion vectors. MIT licence.

struct Trace { // = PoprtTrace
	float4 proj;      // cx, cy, fx, fy
	float2 game;      // game size (px)
	float2 render;    // render size (px)
	float4 sun;       // view direction toward the sun, w strength
	float4 sun_color; // rgb, w angular radius
	uint effects;
	float ao_radius, gi_reach, refl_length;
	int ao_rays, gi_rays, shadow_rays;
	float temporal;
	uint world_tris, card_tris, pad;
	float4 up, sky_horizon, sky_zenith;
};
struct Consts { uint frame, reset; float2 fx; Trace rt; };

RaytracingAccelerationStructure scene : register(t0);
Texture2D<float4> geom : register(t1);    // view normal xyz, view depth w
Texture2D<float4> albedo : register(t2);  // colour, a class / 9
Texture2D<float2> motion : register(t3);  // render px to last frame (y down)
Texture2D<float4> prev0 : register(t4);   // last frame: sun, ao, reflection hit, depth
Texture2D<float4> prev1 : register(t5);   // bounced light
Texture2D<float4> prev2 : register(t6);   // reflected light
ByteAddressBuffer pos : register(t7);     // 9 floats per triangle
StructuredBuffer<uint> color : register(t8);
StructuredBuffer<uint> info : register(t9);
StructuredBuffer<uint> masks : register(t10);
StructuredBuffer<Consts> Kb : register(t11);
RWTexture2D<float4> cur0 : register(u1);
RWTexture2D<float4> cur1 : register(u2);
RWTexture2D<float4> cur2 : register(u3);
RWTexture2D<unorm float4> outSun : register(u4);
RWTexture2D<float4> outGI : register(u5);
RWTexture2D<float4> outRefl : register(u6);
SamplerState lin : register(s0);

static Consts K;
static uint seed;
float rnd()
{
	seed = seed * 747796405u + 2891336453u;
	uint w = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
	return float((w >> 22u) ^ w) / 4294967296.0;
}
float3 unpack(uint c) { return float3(c & 255, (c >> 8) & 255, (c >> 16) & 255) / 255.0; }
float3 vertex(uint tri, uint k) { return asfloat(pos.Load3((tri * 9 + k * 3) * 4)); }
float3 tri_normal(uint tri)
{
	float3 a = vertex(tri, 0), b = vertex(tri, 1), c = vertex(tri, 2);
	return normalize(cross(b - a, c - a));
}
void basis(float3 n, out float3 t, out float3 b)
{
	t = normalize(abs(n.y) < 0.99 ? cross(n, float3(0, 1, 0)) : cross(n, float3(1, 0, 0)));
	b = cross(n, t);
}
float3 cosine_dir(float3 n)
{
	float u = rnd(), v = rnd(), r = sqrt(u), a = 6.2831853 * v;
	float3 t, b;
	basis(n, t, b);
	return normalize(t * (r * cos(a)) + b * (r * sin(a)) + n * sqrt(max(0, 1 - u)));
}
float3 cone_dir(float3 d, float radius)
{
	float u = rnd(), v = rnd(), r = radius * sqrt(u), a = 6.2831853 * v;
	float3 t, b;
	basis(d, t, b);
	return normalize(d + t * (r * cos(a)) + b * (r * sin(a)));
}

// a person's card: its alpha mask at the hit (cards are quads: (bl, br, tr) and (bl, tr, tl))
bool card_solid(uint prim, float2 bary)
{
	uint i = info[K.rt.world_tris + prim];
	float2 st = (i & 0x40000000u) ? float2(bary.x, bary.x + bary.y) : float2(bary.x + bary.y, bary.y);
	uint x = min(uint(st.x * 16), 15u), y = min(uint(st.y * 32), 31u);
	uint word = masks[(i & 0x3fffffffu) * 16 + y / 2];
	return (word >> ((y & 1) * 16 + x)) & 1;
}

bool occluded(float3 o, float3 d, float tmax, bool cards)
{
	RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	RayDesc r = { o, 0.0, d, tmax };
	q.TraceRayInline(scene, 0, 0xFF, r);
	while (q.Proceed())
		if (cards && card_solid(q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
			q.CommitNonOpaqueTriangleHit();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

bool closest(float3 o, float3 d, float tmax, out float t, out uint tri)
{
	RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	RayDesc r = { o, 0.0, d, tmax };
	q.TraceRayInline(scene, 0, 0xFF, r);
	while (q.Proceed())
		if (card_solid(q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
			q.CommitNonOpaqueTriangleHit();
	t = tmax, tri = 0;
	if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
		return false;
	t = q.CommittedRayT();
	tri = q.CommittedGeometryIndex() == 0 ? q.CommittedPrimitiveIndex() : K.rt.world_tris + q.CommittedPrimitiveIndex();
	return true;
}

// sunlight arriving at a surface (shadowed), for bounces and reflections
float3 sunlit(float3 p, float3 n)
{
	float ndl = dot(n, K.rt.sun.xyz);
	if (ndl <= 0)
		return 0;
	return occluded(p + n * 2.0, K.rt.sun.xyz, 1e6, true) ? 0 : K.rt.sun_color.rgb * K.rt.sun.w * ndl;
}

[numthreads(8, 8, 1)]
void trace(uint2 id : SV_DispatchThreadID)
{
	K = Kb[0];
	if (any(id >= (uint2)K.fx))
		return;
	const Trace R = K.rt;
	float4 g = geom[id];
	float z = g.w;
	float2 uv = (id + 0.5) / K.fx;
	if (z <= 0) { // sky, interface
		cur0[id] = float4(1, 1, 0, 0), cur1[id] = 0, cur2[id] = 0;
		outSun[id] = 1, outGI[id] = float4(0, 0, 0, 1), outRefl[id] = 0;
		return;
	}
	seed = (id.x * 1973u + id.y * 9277u + K.frame * 26699u) | 1u;
	float3 n = normalize(g.xyz);
	float2 gp = uv * R.game - 0.5;
	float3 p = float3((gp.x - R.proj.x) * z / R.proj.z, (R.proj.y - gp.y) * z / R.proj.w, z);
	uint cls = (uint)round(albedo[id].a * 9);
	float3 o = p + n * (1.0 + z * 0.0015);
	if (cls == 3) // people face the camera; their cards face the sun: start past their own card
		o = p + R.sun.xyz * 40.0;
	// the landscape is traced as flat pieces of the smooth surface that is drawn: across a hollow they pass above it, and
	// every ray from below them would be blocked. Start on top of them
	float up;
	uint piece;
	if (cls == 1 && closest(p, n, 48, up, piece) && piece < R.world_tris && dot(tri_normal(piece), n) > 0.5)
		o += n * up;

	float sun = 1;
	if ((R.effects & 1) && R.shadow_rays > 0 && (cls == 3 || dot(n, R.sun.xyz) > -0.05)) {
		float hits = 0;
		for (int i = 0; i < R.shadow_rays; i++)
			hits += occluded(o, cone_dir(R.sun.xyz, R.sun_color.w), 1e6, true) ? 1 : 0;
		sun = 1 - hits / R.shadow_rays;
	}
	float ao = 1;
	if ((R.effects & 2) && R.ao_rays > 0) {
		float occ = 0;
		for (int i = 0; i < R.ao_rays; i++) {
			float t;
			uint tri;
			if (closest(o, cosine_dir(n), R.ao_radius, t, tri))
				occ += 1 - t / R.ao_radius;
		}
		ao = 1 - occ / R.ao_rays;
	}
	float3 gi = 0;
	if ((R.effects & 4) && R.gi_rays > 0) {
		for (int i = 0; i < R.gi_rays; i++) {
			float3 d = cosine_dir(n);
			float t;
			uint tri;
			if (closest(o, d, R.gi_reach, t, tri)) {
				float3 hn = tri_normal(tri);
				if (dot(hn, d) > 0)
					hn = -hn;
				gi += unpack(color[tri]) * sunlit(o + d * t, hn) * (1 - t / R.gi_reach);
			}
		}
		gi /= R.gi_rays;
	}
	float3 refl = 0;
	float rhit = 0;
	if ((R.effects & 8) && cls == 4) {
		float3 d = reflect(normalize(p), n);
		float t;
		uint tri;
		float3 sky = lerp(R.sky_horizon.rgb, R.sky_zenith.rgb, sqrt(saturate(dot(d, R.up.xyz))));
		if (closest(o, d, R.refl_length, t, tri)) {
			float3 hn = tri_normal(tri);
			if (dot(hn, d) > 0)
				hn = -hn;
			float far = smoothstep(0.7, 1.0, t / R.refl_length);
			refl = lerp(unpack(color[tri]) * (0.35 + sunlit(o + d * t, hn)), sky, far);
			rhit = 1 - far;
		} else
			refl = sky;
	}

	// history: where this point was last frame
	float2 mv = motion.SampleLevel(lin, uv, 0) / R.render;
	float2 puv = uv + mv;
	float w = R.temporal;
	float4 h0 = 0, h1 = 0, h2 = 0;
	bool valid = !K.reset && all(puv > 0) && all(puv < 1);
	if (valid) {
		h0 = prev0.SampleLevel(lin, puv, 0), h1 = prev1.SampleLevel(lin, puv, 0), h2 = prev2.SampleLevel(lin, puv, 0);
		valid = h0.w > 0 && abs(h0.w - z) < 0.08 * z;
	}
	if (!valid)
		w = 1;
	float4 c0 = float4(lerp(h0.x, sun, w), lerp(h0.y, ao, w), lerp(h0.z, rhit, w), z);
	float4 c1 = float4(lerp(h1.rgb, gi, w), 1);
	float4 c2 = float4(lerp(h2.rgb, refl, w), 1);
	cur0[id] = c0, cur1[id] = c1, cur2[id] = c2;
	outSun[id] = float4(c0.x, 0, 0, 1);
	outGI[id] = float4(c1.rgb, c0.y);
	outRefl[id] = float4(c2.rgb, c0.z);
}
