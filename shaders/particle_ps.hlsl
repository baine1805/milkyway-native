struct PSIn { float4 posH : SV_Position; float4 col : COLOR0; float size : PSIZE; };
float4 main(PSIn i) : SV_Target { return i.col; }