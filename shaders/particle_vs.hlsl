// Vertex shader: draws N points using SV_VertexID
cbuffer DrawCB : register(b0)
{
  uint  gNumPoints;
  float gPointScale;
  float2 gViewport; // width, height
}

StructuredBuffer<float4> gPositions : register(t0); // xyz, w unused

struct VSOut {
  float4 posH : SV_Position;
  float4 col  : COLOR0;
  float  size : PSIZE;
};

VSOut main(uint vid : SV_VertexID)
{
  VSOut o;
  float4 p = gPositions[vid];
  o.posH = float4(p.xyz, 1);
  o.col  = float4(0.8, 0.9, 1.0, 1.0);
  o.size = gPointScale;
  return o;
}