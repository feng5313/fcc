
Texture2D uTex : register(t0);
SamplerState uSamp : register(s0);
// cbuffer 扩到 16 floats (64B) — 前8个基础参数, 后6个 VR 立体重投影
// (与 render_backend_dx11.cpp PSData 严格一致)
cbuffer PSConst : register(b0) {
    float uAlpha; float2 uShadowPad; float uShadowOpacity;
    float uForceOpaque; float uCheckerMode; float2 uCheckerScale;
    float uVrMode;      // 0=关 1=equirect180(VR180标准) 2=equirect(360°全景)
    float uVrYaw;       // 相机yaw(度)
    float uVrPitch;     // 相机pitch(度)
    float uVrTanHalf;   // tan(输出水平FOV/2)
    float uVrEyeHalf;   // (保留占位, 当前投影模型未使用)
    float uVrAspect;    // 输出窗口 高/宽
    float uVrOutProj;   // 输出投影: 0=透视rectilinear(直线平直) 1=圆柱cylindrical(转动畸变恒定)
    float uHdrLin;      // #2564: 1=目标sceneTex线性光(HDR) — 图片纹理为sRGB
                        // 显示域, 写入前 pow2.2 解码 (出口统一ACES/PQ); 默认0=
                        // 显示域直写(与旧8bit行为一致, 透明区不透明区同式)
    float uPremulSample;// (#2847) 1=straight纹理但必须在premul域插值(逐texel
                        // rgb*a后加权求和): 任意缩放采样时透明邻域RGB=0不再把
                        // 半透明边缘压暗(矢量线框暗边根因, #2841结论); 结果已
                        // 预乘, 输出仅再乘图层不透明度
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// VR 球面重投影 — 输出窗口像素 → 相机本地方向(透视/圆柱) → yaw/pitch
// 旋转 → 球面方向 → equirect180/360 反投影回源UV (正规VR播放器渲染方式)
// 源格式: VR180分发标准=SBS每眼1:1等距柱状
// (经度180°×纬度180°, 天顶/天底为帧上下边缘), 非圆形鱼眼。
// 输出投影: rectilinear 转动时主体必然偏离视窗
// 中心 → 1/cos² 边缘拉伸; cylindrical 与像素线性对应 → 任意转动位置畸变恒定。
float2 vrProject(float2 tu) {
    float3 dir;
    if (uVrOutProj > 0.5) {
        // 圆柱(等距圆柱): lon/lat 与像素坐标线性对应, 像素方形(vHalf=hHalf*aspect)
        float lonHalf = atan(uVrTanHalf);                 // 水平视窗半角(弧度)
        float latHalf = atan(uVrTanHalf * uVrAspect);     // 垂直视窗半角(弧度)
        float lon = (tu.x - 0.5) * 2.0 * lonHalf;
        float lat = (0.5 - tu.y) * 2.0 * latHalf;         // 窗口v向下 → lat取负
        float cl = cos(lat);
        dir = float3(sin(lon) * cl, sin(lat), cos(lon) * cl);
    } else {
        // 透视rectilinear: 窗口UV → 相机空间光线 (x右 y上 z前; v向下故nd.y取负)
        float2 nd = (tu - 0.5) * 2.0 * float2(uVrTanHalf, -uVrTanHalf * uVrAspect);
        dir = normalize(float3(nd.x, nd.y, 1.0));
    }
    // yaw 绕 Y 轴
    float cy = cos(radians(uVrYaw)), sy = sin(radians(uVrYaw));
    float3 r1 = float3(dir.x * cy + dir.z * sy, dir.y, -dir.x * sy + dir.z * cy);
    // pitch 绕 X 轴
    float cp = cos(radians(uVrPitch)), sp = sin(radians(uVrPitch));
    dir = float3(r1.x, r1.y * cp - r1.z * sp, r1.y * sp + r1.z * cp);
    float lon = atan2(dir.x, dir.z);                  // [-π,π], 前方=0
    float lat = asin(clamp(dir.y, -1.0, 1.0));        // [-π/2,π/2], 上=+
    if (uVrMode < 1.5) {
        // equirect180: 单眼帧1:1 = 经度180°×纬度180°, 水平中心=正前方
        if (abs(lon) > 1.5707964) return float2(-1.0, -1.0);  // 背后无内容
        return float2(0.5 + lon * 0.3183099, 0.5 - lat * 0.3183099);
    }
    // equirect360: 单眼全景帧
    return float2(0.5 + lon * 0.1591549, 0.5 - lat * 0.3183099);
}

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
            if (uHdrLin > 0.5)
                g = pow(g, 2.2);   // #2564: 编辑器棋盘格同样进线性域
            float a = uAlpha;
            return float4(g, g, g, a);
        }
        float4 c;
        bool premulEd = false;
        if (uVrMode > 0.5) {
            float2 uv = vrProject(tu);
            if (uv.x < 0.0) return float4(0, 0, 0, uAlpha);  // VR180 视野外
            c = uTex.Sample(uSamp, uv);
        } else if (uPremulSample > 1.5) {
            // (#3003风主令#15276/#15290) 纹理本身已是premul(矢量显示RT由
            // vectorShadePass的SRC_ALPHA混合写入, 部分覆盖像素rgb=cov*色=premul):
            // 直出不再乘alpha — 旧路径再乘一次使AA带按cov²暗化, 透明底上每条
            // 填充边界都显出灰/黑线框(边线size=0仍有"灰边线")
            c = uTex.Sample(uSamp, tu);
            premulEd = true;
        } else if (uPremulSample > 0.5) {
            // (#2847) premul域双线性: 逐texel先乘自身alpha再加权求和 —
            // straight纹理(透明区RGB=0)缩小/放大插值不再压暗半透明边缘
            float2 tsz; uTex.GetDimensions(tsz.x, tsz.y);
            float2 b = tu * tsz - 0.5;
            float2 p0 = floor(b);
            float2 fw = b - p0;
            float3 rgbP = float3(0.0, 0.0, 0.0);
            float aP = 0.0;
            [unroll]
            for (int j = 0; j < 2; j++) {
                float wy = (j == 1) ? fw.y : (1.0 - fw.y);
                [unroll]
                for (int i = 0; i < 2; i++) {
                    float w = ((i == 1) ? fw.x : (1.0 - fw.x)) * wy;
                    // 边缘texel tap钳到[0,1](采样器默认WRAP会从左下越界绕到
                    // 对边采样) — 边界语义取边缘重复, 与硬件CLAMP一致
                    float4 s = uTex.SampleLevel(uSamp,
                        saturate((p0 + float2(i, j) + 0.5) / tsz), 0);
                    rgbP += s.rgb * s.a * w;
                    aP   += s.a * w;
                }
            }
            c = float4(rgbP, aP);
            premulEd = true;
        } else {
            c = uTex.Sample(uSamp, tu);
        }
        float a = (uForceOpaque > 0.5) ? uAlpha : c.a * uAlpha;
        float3 rgb = c.rgb;
        if (uHdrLin > 0.5)
            rgb = pow(max(rgb, 0.0), 2.2);   // #2564: sRGB显示域→线性光 (预乘前)
        if (premulEd)
            return float4(rgb * uAlpha, a);  // 已预乘: 只乘图层不透明度
        return float4(rgb * a, a);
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
