
    cbuffer CursorCB : register(b0) {
        float4 cursorPos;   // xy=屏幕坐标, z=1/screenW, w=1/screenH
        float4 cursorParam; // x=radius, y=shape, zw=pad
    };
    struct VS_IN { float2 pos : POSITION; };
    struct VS_OUT { float4 pos : SV_POSITION; float2 local : TEXCOORD0; };
    VS_OUT main(VS_IN i) {
        VS_OUT o;
        float2 screenPos = cursorPos.xy + i.pos * cursorParam.x;
        o.pos.x = screenPos.x * cursorPos.z * 2.0 - 1.0;
        o.pos.y = -(screenPos.y * cursorPos.w * 2.0 - 1.0);
        o.pos.z = 0.0; o.pos.w = 1.0;
        o.local = i.pos;
        return o;
    }
