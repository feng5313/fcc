// (#2737→#14072-1) 纹素对齐纹理合成pass: src以over合成到dstRT的(ox,oy)偏移处。
// 像素中心精确映射: srcPx=dstPx-offset, srcUV=(srcPx+0.5)/srcSize; 落在
// [0,srcW)x[0,srcH)外discard。
// (#14072-1) straight over含除法(旧实现over混合由blend完成: rgb=src.rgb*srcA
// +dst.rgb*(1-srcA)把straight dst当premul混 → 半透明RGB被预乘=显示变暗)。
// dst取快照纹理(C++侧copyTexture, 读写同纹理禁止, srv=t1); clip调制src的
// alpha(t2, 按dstRT的uv采样)。通道掩码复刻旧硬件写掩码: 未勾通道=dst原值。
// Replace直写(无blend状态)。
// (#3208) 域约定铁律: 矢量RT(vectorShadePass SRC_ALPHA blend写入)=premul域
// (render_backend.h renderMesh premulSample=2 铁证)。fur1/shadowRT/glowRT等
// 矢量链RT均为premul → srcPremul=1走premul over(rgbOut=s.rgb+d.rgb*invA,
// premul域直出, 与显示端premulSample=2一致); srcPremul=0(straight外源,
// 画笔dab链)保持旧straight over公式逐位历史口径。
cbuffer CompositeCB : register(b0) {
    float4 coSrcDim;    // srcW, srcH, invSrcW, invSrcH
    float4 coDstOff;    // dstW, dstH, ox, oy (dst像素坐标偏移)
    float4 coClip;      // hasClip(0/1), clipChannel(0=r 1=a), channelMask, srcPremul(0/1)
};
Texture2D srcTex : register(t0);
Texture2D dstTex : register(t1);   // dst快照(straight RGBA8)
Texture2D clipTex : register(t2);
SamplerState coSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    // (#14072-1b) 像素中心精确映射: PS的uv在像素中心=(px+0.5)/dstDim →
    // uv*dstDim=px+0.5; src像素索引=uv*dstDim-0.5-offset。旧实现少减0.5
    // → 采样src的px-offset+1 → 合并笔迹整体偏移(-1,-1)
    float2 srcPx = i.uv * coDstOff.xy - 0.5 - coDstOff.zw;
    if (srcPx.x < 0.0 || srcPx.x >= coSrcDim.x ||
        srcPx.y < 0.0 || srcPx.y >= coSrcDim.y)
        discard;
    float4 s = srcTex.Sample(coSamp, (srcPx + 0.5) * coSrcDim.zw);
    float a = s.a;
    if (coClip.x > 0.5) {
        float4 c = clipTex.Sample(coSamp, i.uv);
        a *= coClip.y > 0.5 ? c.a : c.r;
    }
    float4 d = dstTex.Sample(coSamp, i.uv);   // dst快照(矢量链RT=premul域)
    float dstA = d.a;
    float invA = 1.0 - a;
    float outA = a + dstA * invA;
    float3 rgbOut = d.rgb;
    if (coClip.w > 1.5) {
        // (#3383) mode2: src premul(矢量RT边线/填充) → dst straight(像素层) → 输出straight。
        // premul over残量(d.rgb*dstA=dst premul)+straight归一 — 像素模式烧录: vectorTex
        // premul合成进straight像素层(旧srcPremul=0对premul源rgb*a二次乘=半透明笔迹偏深)。
        if (outA > 0.0)
            rgbOut = (s.rgb + d.rgb * dstA * invA) / outA;
    } else if (coClip.w > 0.5) {
        // (#3208) premul over: src已premul(矢量链RT), 输出保持premul域直出
        // (显示端premulSample=2不乘a) — 旧straight公式对premul源rgb*a二次乘
        // alpha(毛绒边缘/半透明fill over非透明dst=cov²暗化=条纹肚皮偏深根因)
        if (outA > 0.0)
            rgbOut = s.rgb + d.rgb * invA;
    } else {
        if (outA > 0.0)
            rgbOut = (s.rgb * a + d.rgb * dstA * invA) / outA;   // straight over(含除法)
    }
    uint cm = uint(coClip.z + 0.5);
    float rO = (cm & 1u) ? rgbOut.r : d.r;
    float gO = (cm & 2u) ? rgbOut.g : d.g;
    float bO = (cm & 4u) ? rgbOut.b : d.b;
    float aO = (cm & 8u) ? outA : dstA;
    return float4(rO, gO, bO, aO);
}
