
    struct VS_IN { float2 pos : POSITION; float2 uv : TEXCOORD0; };
    struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
    VS_OUT main(VS_IN i) {
        VS_OUT o;
        o.pos = float4(i.pos, 0, 1);
        o.uv = i.uv;
        return o;
    }
