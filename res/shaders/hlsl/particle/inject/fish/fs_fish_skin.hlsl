// ============================================================================
// fs_fish_skin.hlsl — @LUA_INJECT:fs_fish_skin 注入体片段 (HLSL)
// 本文件非独立编译单元: 由 extensions/fish/fish.lua 读取本文件 + bake
// 占位符后经 shader.set_inject(hook=fs_fish_skin, id=fish) 整行替换
// 宿主 res/shaders/hlsl/particle/fs_particle_mesh.hlsl 中的标记行
// `// @LUA_INJECT:fs_fish_skin` (对应GLSL版 inject/fish/fs_fish_skin.glsl)。
// 作用域(宿主mainBody局部): tc(float4)/uv/uB,vB/uwDark/vUV/vType(uint)/
// vTexIdx(int)/vAtlasColor/vSeed/vVel/vNormalVS/vNormalTrueVS/vTangentVS/
// vBitangentVS/vLocalPos/vMeshPos/vColor/vEmNormal(static float4)/
// uAtlasUVs(cbuffer float4[512]直接下标)/uAtlasPages(t14)/uAtlasCount/
// uTextureAtlas(t32, Sample配s0)/uTime + rgb2hsv/hsv2rgb(common/pbr_core.hlsl)/
// fsLightDir()/fragColor,fragUnder(mainBody的inout参数)。
// 占位符: __TB__=槽基, __NV__=变体数 — fish.lua bake() 替换。
// 语法验证: temp/hlslC_inj_fish_fs.hlsl harness (fxc ps_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 鱼缸 fs_fish_skin — 原生UV直采本槽位贴图 + FS柔性场
// (#8774v3) + 自定义色hue — FS每像素GPU执行 ===
// (#2020 模板外置: 源出 extensions/fish/fish.lua GLSL_FS, fish.lua 读取本
//  文件 + bake 占位符后经 shader.set_inject(hook=fs_fish_skin, id=fish) 提交)
// 守卫: vType==6u(FS收到的也是重映射后行为域) && vTexIdx∈[__TB__,__TB__+__NV__)
//   (own-domain槽段范围 → 内置type6鱼(槽62-66)与其他扩展槽段天然排除)
// 占位符: __TB__=槽基, __NV__=变体数 — fish.lua bake() 替换
if(vType == 6u && vTexIdx >= __TB__ && vTexIdx < __TB__ + __NV__){
    // 原生UV直采本槽位贴图(顶点UV=fbx原始值, 如v∈[1,1.5] tile域)。
    // 采样公式=fbx查看器逐像素同一行序: 查看器=翻转上传+REPEAT wrap →
    // row=(1-frac(v))×H; 本槽直传row0=图顶 → 采样行=(1-fract(vUV.y))×槽H。
    // u无翻转(REPEAT列=fract(u))。
    // #8718: 分页atlas — 层=槽位页号(uAtlasPages)
    float4 faT = uAtlasUVs[vTexIdx];
    float2 szT = faT.zw - faT.xy;
    int spFS = vTexIdx - __TB__;
    float4 sk1 = tankSkin[spFS*3+1];   // (swimHz, cruiseSpd, 0, 0)
    float4 sk2 = tankSkin[spFS*3+2];   // (eyeU, eyeV, eyeRu, eyeRv) rUT域
    // envFS=|vVel|/巡航(物理速度包络 — ③眼神光idle门消费)
    float spdFS = length(vVel);
    float envFS = clamp(spdFS / max(sk1.y * 12.0, 1.0), 0.15, 1.30);
    // ★#8779(风主钦定): 采样UV零操作 — 任何采样坐标偏移都有越行采到
    //   邻部件的风险(v3蓝边教训)。
    // ★风主03:04: FS零亮度调制模拟摆动 — 柔性摆动全部由VS几何行波承载。
    float2 rUT = float2(clamp(frac(vUV.x), 0.0, 1.0),
                        1.0 - clamp(frac(vUV.y), 0.0, 1.0));
    float shadeF = 0.0;
    // ① 柔尾PS行波 — **已删除**(#8774六改R16): 旧作用域=rUT.x>0.58(贴图u
    //    分界) — 贴图部件分散布局, u分界不对应身体前后(兰寿贴图右半全部
    //    体表像素在0.45亮度行波中波动=「柔性摆动把大半个身体都变柔性」
    //    观感主根因)。
    // ★风主03:04(去除光影模拟摆动): 删"②长柔背/腹/臀鳍流波" — 旧版采样后
    //    亮度正弦行波 shadeF+=sin(phF2)·flowAmp·4.5 模拟鳍膜柔性流动,
    //    频率=swimHz×0.55≈1.1Hz(钟摆规律), 激活种=soft≥0.62/神仙v2/七彩v35
    //    =红斗鱼/神仙/七彩神仙大鳍膜全域明暗周期波动最显眼(点名物种)。
    //    柔性摆动由VS几何行波承载(①体波/④鳍膜流波/⑥b长丝慢扫, 全mpos),
    //    FS零亮度调制模拟摆动; 采样UV保持零操作(#8779铁律)。
    // ③ 眼神光(#8774"鱼眼转动"): 眼UV窗内亮度梯度随注视方向偏移
    //    (高光跟眼走=瞳孔转动的视觉等效, 零UV操作); 几何眼动(VS球域
    //    旋转)承载眼缘形变, 此处补眼神活性 — 低速观察四周时明显。
    if(sk2.z > 0.001){
        float2 dEv = float2(frac(vUV.x), 1.0 - frac(vUV.y)) - sk2.xy;
        float rEv = length(dEv / max(float2(sk2.z, sk2.w), float2(1e-3, 1e-3)));
        float wEv = 1.0 - smoothstep(0.72, 1.15, rEv);
        if(wEv > 0.004){
            // #8774三改: 眼神光同步VS扫视+注视模型 — 高光随注视方向
            // 跳转后停留(段间快速插值), 低速观察四周时明显。
            // ★#8774v31: 与VS⑤同构双bug根治 — ①率恒定0.9/s(旧sacRateF
            // 随envFS时变×uTime=时间翘曲, 速度包络波动→相位高速滑移=眼区
            // 亮度极快闪烁); ②mix(h(i),h(i+1),fSacF)连续(旧×fSacF段首瞬回
            // 中心=每段1帧亮度跳); ③巡航sin项删(#8774七改"快速游动完全
            // 冻结"对齐VS, 巡航眼神光恒定)。
            // ★v33: 与VS⑤门同步 0.22~0.65→0.55~1.05 — 慢速巡游眼神光
            // 满幅(idle同款扫视活性), 仅快速游动冻结(风主#8774钦定)。
            float idleF = 1.0 - smoothstep(0.55, 1.05, envFS);
            float tSacF = uTime * 0.9 + vSeed * 17.0;
            float iSacF = floor(tSacF);
            float fSacF = smoothstep(0.0, 0.15, frac(tSacF));
            float h1aF = frac(sin(iSacF * 12.9898 + vSeed * 78.233)
                               * 43758.5453);
            float h1bF = frac(sin((iSacF + 1.0) * 12.9898 + vSeed * 78.233)
                               * 43758.5453);
            float lookF = idleF
                        * (lerp(h1aF, h1bF, fSacF) - 0.5) * 0.9;
            shadeF += wEv * 0.40 * lookF * sign(dEv.x);
        }
    }
    float2 uvT = lerp(faT.xy + szT*0.006, faT.zw - szT*0.006, rUT);
    tc = uTextureAtlas.Sample(s0, float3(uvT, (float)uAtlasPages[vTexIdx]));
    // 软件背面剔除(#8854俯视见肚根因): alpha混合无深度测试, 同mesh三角形
    // 按索引序绘制=后画的背面(远面)覆盖正面 → 俯视(背朝相机)时腹面后画
    // 覆盖背面=见肚皮。剔除法线背离相机的三角形(引擎内置鱼同款语义,
    // fbx原生UV不走内置isBodyU剔除=注入自理)。侧视: 背腹面法线±Y⊥视线
    // (dot≈0>-0.02不剔), 侧面大面承载观感零影响。
    // ★#1931(风主"屏幕左侧z向游动的鱼右侧小部分完全穿模不可见"根治):
    // 旧式dot(n,(0,0,1))以【屏心视轴】判定所有像素 — z向游动鱼在屏幕边缘
    // 时真实视线向量含显著xy分量: 鱼头朝相机且向屏心漂移ε>1.15°时, 内侧
    // (朝屏心)flank法线z分量=−sinε被误判背面整片剔除(该flank几何上正对
    // 相机), 右侧小部分穿模不可见; 屏幕右缘镜像同理(左侧小部分)。修:
    // 按片元真实视线向量判定 — 法线空间+z=朝相机(VS far-flank dot=−1被剔
    // 同源), 片元→相机 T=normalize(−vLocalPos.xy, +vLocalPos.z)(vLocalPos=
    // (世界xy, viewZ), 相机位于世界(0,0,cameraDist)); 屏心处T≡(0,0,1)与
    // 旧语义严格一致(零回归), 边缘处内/外flank与几何朝向一致。
    // ★薄片豁免根治(风主"垂直屏幕+弯曲时些微穿模"): #1931时代鱼pass无深度
    // 测试需硬剔(-0.02)承担全部遮挡; #8202鱼pass已真z-test(LEQUAL+写深度)后,
    // 遮挡职责由深度测试像素级承担。全mesh硬剔的残余毒害=鳍/尾薄片: 两面法线
    // 相反(dot≈±sin摆角, 弯曲摆动±0.6)且edge-on两面均可见, 剔任意一面=缺面
    // 穿模; 身体弯曲flank法线偏转±0.71亦不可剔。阈值放宽到-0.75: 仅深背面
    // (端面/远侧壁)剔除保留过度绘制优化, 浅背面由深度测试兜底, 薄片/弯曲
    // flank永不误剔。内置鱼isBodyU门控(鳍尾utag0-3永不剔)同语义。
    float3 toCamF = normalize(float3(-vLocalPos.xy, vLocalPos.z));
    // ★深背面剔除=零颜色+保留深度写入(非discard): 鱼pass真z-test写深度下
    // discard连深度一起丢→深度洞→垂直屏幕+弯曲时对面段内面暴露=穿模;
    // premultiplied(src=0)零色不污染颜色, 深度照写, 自遮挡语义完整
    // ★#2034鳍域豁免(风主"垂直屏幕摆尾时尾鳍穿模"): 转弯bend 0.95rad(54°)+
    // 摆尾波斜率叠加后鳍面法线n·toCam可达-0.81~-0.99, -0.75阈值误剔弯曲鳍
    // 朝相机的凹面(法线背向相机)=零色+写深挡住后方凸面=尾鳍穿模洞 —
    // VS注入对鳍域顶点vMeshPos.z+10哨兵(该通道uvRaw本未初始化, 挪用零冲突),
    // 鳍域永不剔(内置鱼isBodyU"鳍尾永不剔"同语义), 身体深背面剔除保留。
    if(vMeshPos.z < 5.0 &&
       dot(normalize(vNormalTrueVS), toCamF) < -0.75){
        fragColor = float4(0.0, 0.0, 0.0, 0.0);
        fragUnder = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }
    // #8774v4: 光影调制在采样后(v3曾置于采样前=被重采样覆盖从未生效)
    tc.rgb *= 1.0 + shadeF;
    // ★#1931(风主"亮度自动法线贴图, 开启法线贴图参数则启用"): 发射器
    // normalMapEnabled(vEmNormal.x>0.5)时采样本鱼法线槽(槽=vTexIdx+__NV__,
    // lua端亮度Sobel生成, 与albedo同尺寸同布局=同rUT映射零对位差;
    // tN.a<0.5=槽未上传→跳过=平法线), 法线微扰与几何法线的漫反射差分调制tc
    // (引擎PBR在注入块之后的pbrShadeMesh内以几何法线统一执行, 此处只做
    // 差分增强不污染baseColor结构)。切线系: TZn=cross(vTangentVS,
    // vBitangentVS)=mesh+Z=贴图右(体轴头左尾右), vBitangentVS=mesh+Y=
    // 贴图上 — 与lua Sobel生成约定(nx=-dHdx右, ny=+dHdy下=OpenGL绿朝上
    // bump)逐轴配对一致。L=fsLightDir()引擎单一事实源(#8865公式+vCamPitch
    // 世界固定光); 双面翻转=pbrShadeMesh同款N.z<0语义。
    if(vEmNormal.x > 0.5){
        int slotN = vTexIdx + __NV__;
        if(slotN < uAtlasCount){
            float4 faN = uAtlasUVs[slotN];
            float2 szN = faN.zw - faN.xy;
            float4 tN = uTextureAtlas.Sample(s0,
                float3(lerp(faN.xy + szN*0.006, faN.zw - szN*0.006, rUT),
                     (float)uAtlasPages[slotN]));
            if(tN.a > 0.5){
                float3 nTS = tN.xyz * 2.0 - 1.0;
                float kN = clamp(vEmNormal.y, 0.0, 2.0);
                float3 TZn = cross(vTangentVS, vBitangentVS);
                float3 n0N = normalize(vNormalVS);
                float3 NpN = normalize(n0N
                    + (TZn * nTS.x + vBitangentVS * nTS.y) * kN * max(nTS.z, 0.2));
                if(n0N.z < 0.0){ n0N = -n0N; NpN = -NpN; }
                float3 LN = fsLightDir();
                tc.rgb *= 1.0 + (max(dot(NpN, LN), 0.0)
                               - max(dot(n0N, LN), 0.0)) * kN * 1.4;
            }
        }
    }
    // 解剖站坐标改用原生UV(PBR细节/微纹理按皮肤图坐标采样)
    // ★#1931 fix6(风主"暹罗虎尾鳍膜全透"根治): 薄膜透射补偿 — 尾扇/侧鳍为
    // 竖直扇面, 法线⊥顶光(默认roll90/pitch90)→NdotL≈0, PBR只剩ambient通道
    // → 半透膜(a<0.97)观感≈全透(t2实锤: 水平背鳍亮绿可见/竖直尾扇同色膜
    // 隐形=光照几何而非alpha阈值)。真实薄膜=透射体, 透射亮度与受光朝向
    // 无关 → 对受光不足的膜像素做albedo透射补偿: ndl越低补偿越强(受光
    // 充分面零补偿防过曝); 不透明体像素(a≥0.97)不补偿。
    // ★R3(风主"尾鳍尾部还是全透"): 尾梢渐隐带根治 — 贴图扇缘膜为素材软边
    // 渐隐带(alpha 0.05~0.4, 实测源图扇缘20px带内alpha 110→0), 乘法透射
    // 补偿存在物理局限: 混合结果∝rgb×a, a≤0.4时补偿后终亮度仍≈背景
    // (实测渐隐带final≈(25,51,32)=不可见, 扇缘亮白(158,170,166)外12px即
    // 黑; mesh UV量化覆盖贴图膜缘delta<2px=几何无截断)。真实鱼膜边缘的
    // 可见性来自薄膜散射(光穿膜散射等效提高遮盖力): 对受光不足膜像素钳
    // 最低有效alpha(ndl≈0→≥0.35, 终亮度与主体膜渐变衔接; 受光面compM→0
    // 零影响)。
    float ndlM = max(dot(normalize(vNormalVS), fsLightDir()), 0.0);
    if(tc.a < 0.97 && tc.a >= 0.02){
        float compM = clamp((0.65 - ndlM) * 1.35, 0.0, 1.0);
        tc.rgb *= 1.0 + compM * 1.6;
        tc.a = max(tc.a, compM * 0.35);
    }
    uB = rUT.x; vB = rUT.y;
    // 透明像素剔除: 显式chroma key 抠掉的幕布像素若不剔会写深度成
    // "看不见的墙"(本扩展无keys → alpha恒1不触发; 对显式声明素材通用)
    if(tc.a < 0.02) discard;
    // ★#8774v3(风主"自定义颜色只改变贴图色相, 不是改变顶点颜色"): hue替换
    // 旋转 — 饱和度/明度全保留(皮肤纹理结构不丢), 灰白低饱和像素(白肚/灰鳍)
    // hsv语义下自动免疫。
    // ★#8774v38b: 引擎侧根治后本块原生激活 — VS对合法用户色相(0≤hue<360,
    // CS端hueHoldB守卫让位pitchEMA)走昆虫同源路径 hsl2rgb→vColor+vAtlasColor=0。
    // ★#8774v39根治(风主"实际渲染效果和设置色相不一致且毫无对应关系"):
    // 旧手写max分支提取 fract((g-b)/d) **漏除6** — RGB色相h∈[0,1)的标准
    // 公式是 (g-b)/(6d)(UI调色板回写particle_ui L3255 / pbr_core.rgb2hsv
    // L47全链正确, 唯独此处错)。漏除6后(g-b)/d∈[-1,1]被fract非线性折叠:
    // 实测算例 — 设黄60°→vColor=(C,C,0)→fract(1)=0→渲染红; 设橙30°→
    // (C,.5C,0)→fract(.5)=.5→渲染青; 设紫270°→(.5C,0,C)→fract(.5+2/3)
    // =.167→渲染黄 — 色相彻底扭曲=毫无对应关系直接根因。
    // 根治: 删手写公式, 复用引擎rgb2hsv(注入作用域已可见, 下方本块已在
    // 调用) — hsl2rgb与rgb2hsv精确互逆(逐分支数学验证), 且vColor的均匀
    // 缩放×(1+lit·0.35)不变rgb2hsv色相 → 渲染色相≡UI设置色相(与UI色块
    // 显示HSL→RGB/调色板RGB→HSL回写全链单一语义)。
    if(vAtlasColor == 0){
        float3 cU = max(vColor.rgb, float3(0.0, 0.0, 0.0));
        float mxU = max(cU.r, max(cU.g, cU.b));
        float mnU = min(cU.r, min(cU.g, cU.b));
        float dU = mxU - mnU;
        if(dU > 1e-4 && mxU > 1e-4){
            float hueF = rgb2hsv(cU).x;   // 用户色相精确还原(标准6段公式)
            float3 hsvF = rgb2hsv(tc.rgb);
            hsvF.x = hueF;
            tc.rgb = hsv2rgb(hsvF);
        }
    }
    // 水下氛围: 深度蓝移 + 湿滑边缘光(侧视轮廓冷光)
    float uwT2 = clamp(uwDark, 0.0, 1.0);
    if(uwT2 > 0.003){
        tc.rgb = lerp(tc.rgb, tc.rgb * float3(0.62,0.80,1.02) + float3(0.004,0.026,0.060),
                     uwT2 * 0.70);
    }
    float rimT = pow(1.0 - clamp(abs(vNormalTrueVS.z), 0.0, 1.0), 3.0);
    tc.rgb += float3(0.10,0.15,0.20) * rimT * 0.28;
}
