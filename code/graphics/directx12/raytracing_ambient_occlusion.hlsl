// Stock deferred ambient occlusion, staged as one ambient-only pass.
cbuffer AmbientOcclusionConstants : register(b0)
{
	row_major float3x4 viewToWorld;
	float4 viewOriginAndNear;
	float4 aoProfile; // packed far, radius, strength
	float4 aoBias; // minimum and maximum normal bias
	uint4 cast;
};
Texture2D<float4> positions : register(t0);
Texture2D<float4> normals : register(t1);
RaytracingAccelerationStructure shadowScene : register(t2);
RWTexture2D<float> visibility : register(u0);

static const float BiasRampDistance = 2000.0;
static const float2 PoissonDisc[16] = {
	float2(-0.76275, -0.3432573),
	float2(-0.5226235, -0.8277544),
	float2(-0.3780261, 0.01528688),
	float2(-0.7742821, 0.4245702),
	float2(0.04196143, -0.02622231),
	float2(-0.2974772, -0.4722782),
	float2(-0.516093, 0.71495),
	float2(-0.3257416, 0.3910343),
	float2(0.2705966, 0.6670476),
	float2(0.4918377, 0.1853267),
	float2(0.4428544, -0.6251478),
	float2(-0.09204347, 0.9267113),
	float2(0.391505, -0.2558275),
	float2(0.05605913, -0.7570801),
	float2(0.81772, -0.02475523),
	float2(0.6890262, 0.5191521)
};

// Exact depth encoding shared by the stock G-buffer shader (z-compress.sdr).
float uncompressDepth(float compressed) {
	float linear_mult;
	float exponent_mult;
	float offset;

	if(compressed < -1000.0) {
		linear_mult = -1000.0;
		exponent_mult = log2(1000.0 / 65000.0) / (100000.0 - aoProfile.x);
		offset = 100000.0;
	}
	else if (compressed < -10.0) {
		linear_mult = -6.98947320727;
		exponent_mult = 0.00007382062;
		offset = 3000.0;
	}
	else if (compressed < -0.1) {
		linear_mult = -0.10000000000;
		exponent_mult = 0.00094912231;
		offset = 3000.0;
	}
	else if (compressed < 0.0) {
		linear_mult = -0.10000000000;
		exponent_mult = 0.00928910863;
		offset = 3000.0;
	}
	else if (compressed < 0.1) {
		return compressed * -100.0;
	}
	else if (compressed < 20.0) {
		linear_mult = 0.05550473078;
		exponent_mult = 0.08493173544;
		offset = 0.0;
	}
	else {
		linear_mult = 11.53589613947;
		exponent_mult = 0.00793869919;
		offset = 0.0;
	}

	return -(log2(compressed / linear_mult) / exponent_mult + offset);
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
	uint2 extent;
	visibility.GetDimensions(extent.x, extent.y);
	if (any(thread.xy >= extent)) {
		return;
	}
	const float radius = aoProfile.y;
	const float strength = aoProfile.z;
	const uint samples = min(cast.y, 16u);
	const float3 packed = positions.Load(int3(thread.xy, 0)).xyz;
	const float3 viewPosition = float3(packed.xy, uncompressDepth(packed.z));
	const float3 viewNormal = normals.Load(int3(thread.xy, 0)).xyz;
	const float distanceSquared = dot(viewPosition, viewPosition);
	const float nearSquared = viewOriginAndNear.w * viewOriginAndNear.w;
	if (!all(isfinite(viewPosition)) || !all(isfinite(viewNormal)) || dot(viewNormal, viewNormal) == 0.0 ||
		distanceSquared < nearSquared || samples == 0 || radius <= 0.001 || strength <= 0.0) {
		visibility[thread.xy] = 1.0;
		return;
	}

	const float3x3 rotation = (float3x3)viewToWorld;
	const float3 worldPos = mul(rotation, viewPosition) + viewOriginAndNear.xyz;
	const float3 normal = normalize(mul(rotation, viewNormal));
	const float bias = lerp(aoBias.x, aoBias.y, saturate(sqrt(distanceSquared) / BiasRampDistance));
	const float3 origin = worldPos + normal * bias;
	const float3 up = abs(normal.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
	const float3 tangent = normalize(cross(up, normal));
	const float3 bitangent = cross(normal, tangent);
	const float angle = frac(52.9829189 * frac(dot(float2(thread.xy) + 0.5, float2(0.06711056, 0.00583715)))) * 6.2831853;
	float sinR, cosR;
	sincos(angle, sinR, cosR);
	float occlusion = 0.0;
	for (uint i = 0; i < samples; ++i) {
		const float2 p = PoissonDisc[i];
		const float2 rotated = float2(p.x * cosR - p.y * sinR, p.x * sinR + p.y * cosR);
		RayDesc ray;
		ray.Origin = origin;
		ray.Direction = normalize(tangent * rotated.x + bitangent * rotated.y +
			normal * sqrt(max(1.0 - dot(rotated, rotated), 0.0)));
		ray.TMin = 0.001;
		ray.TMax = radius;
		// Distance falloff needs the CLOSEST committed opaque triangle.
		// Accept-first (correct for binary shadow visibility) is wrong here.
		RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
		query.TraceRayInline(shadowScene, RAY_FLAG_NONE, cast.x, ray);
		while (query.Proceed()) {}
		if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
			occlusion += 1.0 - saturate(query.CommittedRayT() / radius);
		}
	}
	visibility[thread.xy] = pow(saturate(1.0 - occlusion / float(samples)), strength);
}
