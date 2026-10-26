// ============================================================================
// 流光·点光 resolve (事务#2416 两遍法deferred lighting):
// Pass 2c-1: 点光/阴影粒子(能量输出) additive累积到能量RT
//            (rgb=光色·e_i, a=覆盖e_i; e_i=tc.a·k·sN·|b| 分摊能量)
// 本shader(Pass 2c-2): 能量RT×主场景快照 → 光照合成(全屏大三角)。
//   照亮 = HDR曝光式乘法增益(项目滤镜HDR同源公式 pixel×2^ev):
//     gain = 1+光能×光色 → final=scene×gain — 暗部提升少/亮部提升多,
//     纹理对比度完整保留(非lerp到固定色的雾化遮罩);
//     高能核心过曝向白推进(端点亮度1.0全白: wb项, scene+(1-scene)=1)。
//   变暗 = 阴影乘法压暗 final=scene×(1-cov) (端点-1.0全黑)。
// 输出=最终色(a=1直写, 正统deferred resolve; premult over下覆盖粒子RT)。
// 场景快照: render()侧 CopyResource(主RT→sceneCopy) 惰性建(格式尺寸匹配)。
// t0=能量RT, t1=主场景快照; 全屏VS复用kFxaaVS(GL直通语义vUV)→PS同源翻转。
// ============================================================================
Texture2D uTex : register(t0);
Texture2D uScene : register(t1);
SamplerState s1 : register(s1);   // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗
    float3 _p0;
    float4 uSceneRect;   // overlay矩形归一xy zw(粒子RT UV→sceneCopy UV映射)
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    float2 uvS = vUV;                       // 粒子RT域UV(能量RT同域)
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uTex.SampleLevel(s1, vUV, 0.0);
    if(e.a < 0.004) discard;   // 背景区早退(能量RT清0)
    // scene采样: 粒子RT UV→窗口域(sceneCopy)=overlay矩形映射
    float2 uvC = float2(uvS.x, 1.0 - uvS.y);
    float2 sceneUV = uSceneRect.xy + uvC * uSceneRect.zw;
    float3 scene = uScene.SampleLevel(s1, sceneUV, 0.0).rgb;
    float cov = saturate(e.a * 1.15);   // 覆盖度(能量→光照强度)
    if(uMode < 0.5){
        // 照亮 = screen混合(Photoshop screen/物理感光同源):
        // lit = scene+(1-scene)·f — 暗部提亮多/亮部提亮少, 对比度与
        // 纹理保留, 天然无中途饱和白斑(渐近白不突变); 亮度滑条全程
        // 单调渐亮; 仅亮度1.0(e.a>0.92)由wb达成全白端点
        float3 lcN = e.rgb / max(e.a, 1e-4);
        float3 f = saturate(lcN * e.a * 0.9);
        float3 lit = scene + (1.0 - scene) * f;
        float wb = saturate((e.a - 0.92) * 12.0);
        float3 col = lit + (1.0 - lit) * wb;
        return float4(col, 1.0);
    }
    // 变暗: 阴影乘法压暗(端点-1.0全黑)
    return float4(scene * (1.0 - cov), 1.0);
}
