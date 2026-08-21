
Texture2D uTex : register(t0);
SamplerState uSamp : register(s0);
cbuffer PSConst : register(b0) { 
    float uAlpha; float2 uShadowPad; float uShadowOpacity; 
    float uForceOpaque; float uCheckerMode; float2 uCheckerScale;
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float2 mn = uShadowPad; float2 mx = float2(1,1) - uShadowPad;
    bool in_ = (i.uv.x>=mn.x && i.uv.x<=mx.x && i.uv.y>=mn.y && i.uv.y<=mx.y);
    if (in_) {
        float2 tu = (i.uv - mn) / max(mx - mn, float2(0.0001,0.0001));
        if (uCheckerMode > 0.5f) {
            // GPU直接计算棋盘格: 每格uCheckerScale个纹理像素
            float2 c = floor(tu * uCheckerScale);
            float checker = fmod(c.x + c.y, 2.0);
            float g = lerp(102.0/255.0, 153.0/255.0, checker);
            float a = uAlpha;
            return float4(g, g, g, a);
        }
        float4 c = uTex.Sample(uSamp, tu);
        float a = (uForceOpaque > 0.5) ? uAlpha : c.a * uAlpha;
        return float4(c.rgb * a, a);
    } else {
        float dx=0,dy=0;
        if(i.uv.x<mn.x) dx=(mn.x-i.uv.x)/max(uShadowPad.x,0.0001);
        else if(i.uv.x>mx.x) dx=(i.uv.x-mx.x)/max(uShadowPad.x,0.0001);
        if(i.uv.y<mn.y) dy=(mn.y-i.uv.y)/max(uShadowPad.y,0.0001);
        else if(i.uv.y>mx.y) dy=(i.uv.y-mx.y)/max(uShadowPad.y,0.0001);
        float d=sqrt(dx*dx+dy*dy);
        float s=uShadowOpacity*exp(-4.0*d*d)*(1.0-smoothstep(0.85,1.0,d));
        return float4(0,0,0,s*uAlpha);
    }
}
