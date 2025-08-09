// Dummy compute: add a tiny delta to a buffer (placeholder for PM kernels)
RWStructuredBuffer<float4> gBuffer : register(u0); // xyz, w

cbuffer SimCB : register(b0)
{
  float dt;
  float t;
  float3 pad0;
}

[numthreads(256,1,1)]
void main(uint3 tid : SV_DispatchThreadID)
{
  // *** Placeholder: in real sim this is where we'd integrate positions/velocities
  float4 v = gBuffer[tid.x];
  v.xyz += 0.0001.xxx; // makes something happen
  gBuffer[tid.x] = v;
}