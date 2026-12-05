// Stock deferred point/cone/tube visibility, one local light per dispatch.
// Keep G-buffer decoding, masks, bias and Poisson taps in sync with shadows.sdr.
cbuffer PointVisibilityConstants : register(b0)
{
	row_major float3x4 viewToWorld;
	float4 viewOriginAndNear;
	float4 viewLightCenterAndFar;
	float4 radiiAndBias;
	uint4 cast; // mask, samples, shape (0 point / 1 cone / 2 tube), dual-cone flag
	float4 shapeVectorAndValue; // cone direction + outer cosine, or extended tube vector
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
		exponent_mult = log2(1000.0 / 65000.0) / (100000.0 - viewLightCenterAndFar.w);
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

float traceVisibility(float3 origin, float3 direction, float lightDistance)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = direction;
	ray.TMin = 0.001;
	ray.TMax = lightDistance;
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH |
		RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
	// No facing-cull flags: like the stock TLAS, triangle casters are two-sided.
	query.TraceRayInline(shadowScene, RAY_FLAG_NONE, cast.x, ray);
	while (query.Proceed()) {}
	return query.CommittedStatus() == COMMITTED_NOTHING ? 1.0 : 0.0;
}

// Port of the stock reflection-nearest sphere point on a shortened
// cylinder (deferred-f.sdr). Shape vector is modelView * (0,0,-scale.z,0).
bool selectTubeEmitter(float3 viewPosition, float3 reflection, out float3 towardLight)
{
	const float3 beam = shapeVectorAndValue.xyz;
	const float beamLength = length(beam);
	if (!isfinite(beamLength) || beamLength <= 0.0) {
		towardLight = 0.0;
		return false;
	}
	const float3 axis = beam / beamLength;
	const float radius = radiiAndBias.x;
	const float3 source = (viewLightCenterAndFar.xyz - axis * radius) - viewPosition;
	const float segmentLength = length(beam - 2.0 * radius * axis);
	const float3 perpendicular = cross(reflection, axis);
	const float3 residual = source - reflection * dot(source, reflection) - perpendicular * dot(source, perpendicular);
	const float numerator = dot(residual, residual);
	const float denominator = dot(axis, residual);
	if (!isfinite(numerator) || !isfinite(denominator) || !isfinite(segmentLength)) {
		towardLight = 0.0;
		return false;
	}
	float nearest = 0.0;
	if (denominator == 0.0) {
		if (numerator == 0.0) {
			// Stock has no defined nearest point for the 0/0 case.
			towardLight = 0.0;
			return false;
		}
		// Preserve the endpoint that the stock sign of division and
		// clamp would select, without issuing a division by zero.
		nearest = (asuint(denominator) & 0x80000000) != 0 ? 0.0 : segmentLength;
	} else {
		nearest = clamp(numerator / denominator, 0.0, segmentLength);
	}
	towardLight = source - axis * nearest;
	return all(isfinite(towardLight));
}

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
	uint2 size;
	visibility.GetDimensions(size.x, size.y);
	if (any(thread.xy >= size)) {
		return;
	}
	const float3 position = positions.Load(int3(thread.xy, 0)).xyz;
	const float3 viewPosition = float3(position.xy, uncompressDepth(position.z));
	const float3 viewNormal = normals.Load(int3(thread.xy, 0)).xyz;
	const float viewDistanceSq = dot(viewPosition, viewPosition);
	const float nearSquared = viewOriginAndNear.w * viewOriginAndNear.w;
	if (!all(isfinite(viewPosition)) || !all(isfinite(viewNormal)) ||
		viewDistanceSq < nearSquared || dot(viewNormal, viewNormal) == 0.0) {
		// Unlike the lighting pass, visibility has to populate every pixel.
		visibility[thread.xy] = 1.0;
		return;
	}

	// Same spherical emitter point selected by ExpandLightSize in
	// deferred-f.sdr. For an exactly centered reflection or a point
	// emitter the correction is zero, rather than a 0/0 normalization.
	const float3 normal = normalize(viewNormal);
	const float3 reflection = reflect(viewPosition / sqrt(viewDistanceSq), normal);
	float3 towardLight = viewLightCenterAndFar.xyz - viewPosition;
	const float sourceRadius = radiiAndBias.y;
	const bool coneShape = cast.z == 1;
	if (cast.z == 2 && !selectTubeEmitter(viewPosition, reflection, towardLight)) {
		visibility[thread.xy] = 1.0;
		return;
	}
	if (!coneShape && sourceRadius > 0.0) {
		const float3 centerToRay = max(dot(towardLight, reflection), sourceRadius) * reflection - towardLight;
		const float correctionLen = length(centerToRay);
		if (correctionLen > 0.0) {
			towardLight += centerToRay * saturate(sourceRadius / correctionLen);
		}
	}
	const float lightDistance = length(towardLight);
	if (!isfinite(lightDistance) || lightDistance <= 0.001 || lightDistance > radiiAndBias.x) {
		// A degenerate segment cannot be traced; outside the influence
		// radius the stock point-light receiver discards independently.
		visibility[thread.xy] = 1.0;
		return;
	}
	if (coneShape) {
		// Cone visibility aims at the actual center, not the point
		// light's Fresnel-reflection-selected spherical emitter point.
		const float coneDot = dot(-towardLight / lightDistance, shapeVectorAndValue.xyz);
		if ((cast.w != 0 ? abs(coneDot) : coneDot) < shapeVectorAndValue.w) {
			visibility[thread.xy] = 1.0;
			return;
		}
	}
	const float3x3 rotation = (float3x3)viewToWorld;
	const float3 worldPos = mul(rotation, viewPosition) + viewOriginAndNear.xyz;
	const float3 worldNormal = normalize(mul(rotation, normal));
	const float3 worldLight = normalize(mul(rotation, towardLight));
	const float bias = lerp(radiiAndBias.z, radiiAndBias.w, saturate(sqrt(viewDistanceSq) / BiasRampDistance));
	const float3 origin = worldPos + worldNormal * bias;
	const float cone = sourceRadius / max(lightDistance, 1.0e-3);
	const uint samples = min(cast.y, 16u);
	if (samples <= 1 || cone <= 0.0) {
		visibility[thread.xy] = traceVisibility(origin, worldLight, lightDistance);
		return;
	}

	const float3 up = abs(worldLight.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
	const float3 tangent = normalize(cross(up, worldLight));
	const float3 bitangent = cross(worldLight, tangent);
	// gl_FragCoord is at the pixel center; preserve the stock noise seed.
	const float2 seed = float2(thread.xy) + 0.5;
	const float angle = frac(52.9829189 * frac(dot(seed, float2(0.06711056, 0.00583715)))) * 6.2831853;
	float sinR, cosR;
	sincos(angle, sinR, cosR);
	float sum = 0.0;
	for (uint i = 0; i < samples; ++i) {
		const float2 p = PoissonDisc[i];
		const float2 rotated = float2(p.x * cosR - p.y * sinR, p.x * sinR + p.y * cosR);
		const float3 sampleDir = normalize(worldLight + (tangent * rotated.x + bitangent * rotated.y) * cone);
		sum += traceVisibility(origin, sampleDir, lightDistance);
	}
	visibility[thread.xy] = sum / float(samples);
}
