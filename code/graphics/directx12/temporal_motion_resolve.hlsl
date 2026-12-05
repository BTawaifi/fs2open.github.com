// Matches TemporalMotionConstants. Raster jitter is applied in full-image UV
// with Y down. Geometry already writes unjittered vectors, and inverse depth
// from the same visible sample (including cockpit depth when it covers world).
cbuffer MotionConstants : register(b0)
{
	column_major float4x4 currentToPreviousClip;
	float4 viewport;
	float4 depth;
	float4 jitter;
	column_major float4x4 currentToPreviousSkyClip;
};
Texture2D<float> worldDepth : register(t0);
Texture2D<float4> geometryMotion : register(t1);
RWTexture2D<float2> motionOutput : register(u0);
RWTexture2D<float> depthOutput : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 thread : SV_DispatchThreadID)
{
	uint2 extent;
	depthOutput.GetDimensions(extent.x, extent.y);
	if (any(thread.xy >= extent)) {
		return;
	}

	float3 drawn = geometryMotion.Load(int3(thread.xy, 0)).xyz;
	bool authored = all(isfinite(drawn)) && abs(drawn.x) < 100.0 && drawn.z > 0.0;
	const float rawWorld = worldDepth.Load(int3(thread.xy, 0));
	const float world = isfinite(rawWorld) ? saturate(rawWorld) : 1.0;
	float inverseDepth = authored ? drawn.z : (1.0 - world) / depth.x + world / depth.z;
	depthOutput[thread.xy] = saturate((depth.z / (depth.z - depth.y)) * (1.0 - depth.y * inverseDepth));

	float2 motion = 0.0;
	if (depth.w != 0.0) {
		if (authored) {
			motion = drawn.xy;
		} else {
			float2 uv = (float2(thread.xy) + 0.5) / float2(extent) - jitter.xy;
			float2 viewportUv = (uv - viewport.xy) / viewport.zw;
			const float4 clip = float4(viewportUv.x * 2.0 - 1.0, 1.0 - viewportUv.y * 2.0, world, 1.0);
			const float4 previous = jitter.z != 0.0 && rawWorld == 1.0
				? mul(currentToPreviousSkyClip, clip) : mul(currentToPreviousClip, clip);
			if (all(isfinite(previous)) && previous.w > 0.0) {
				float2 previousViewportUv = previous.xy / previous.w * float2(0.5, -0.5) + 0.5;
				float2 candidate = previousViewportUv * viewport.zw + viewport.xy - uv;
				if (all(isfinite(candidate))) {
					motion = clamp(candidate, -65504.0, 65504.0);
				}
			}
		}
	}
	motionOutput[thread.xy] = motion;
}
