
    cbuffer BrushCB : register(b0) {
        float4 brushParams;
        float4 brushColor;
        float4 brushDim;
        float4 brushPad;
        float4 brushGrad;   // (#2678渐变) 与PS侧同尺寸(VS不读, 保证cbuffer视图一致)
        float4 brushGrad2;
        float4 brushGrad3;
    };
    struct VS_IN { float2 pos : POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };
    struct VS_OUT { float4 pos : SV_POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };
    VS_OUT main(VS_IN i) {
        VS_OUT o;
        float2 ndc;
        ndc.x = i.pos.x * brushDim.z * 2.0 - 1.0;
        ndc.y = -(i.pos.y * brushDim.w * 2.0 - 1.0);
        o.pos = float4(ndc, 0, 1);
        o.corner = i.corner;
        o.dabSeed = i.dabSeed;
        return o;
    }
