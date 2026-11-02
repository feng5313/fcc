// ============================================================================
// fs_fish.hlsl — 鱼群实体 mesh 着色分支 (type6, mainBody内展开)
// 从 fs_particle_mesh.hlsl mainBody 拆出 (#10646 类型模块化)。
// 锦鲤分区UV/绯盘墨斑/PBR湿鳞/水下暗化/3D眼盘。
// 引用外层局部 uv (mesh 原始 UV) / endFade / atmosW, 文本展开语义等价。
// (雪花体积密度分支在同域文件 fs_snowvol.hlsl)
// ============================================================================

  // 鱼群实体 mesh: 皮肤贴图+体形光影
   if(vType==6u){
      // ═══ 鱼群 FS ═══
      // 架构: 贴图承载全部颜色(标准图真值配色/鳃裂/嘴线/眼 全预生成进atlas)
      //       FS只做物理光照(pbrShadeMesh物种表) + fresnel湿滑 + 自定义色 + 水下变暗
      // 贴图布局: 身体v∈[0,0.85](0背缝→0.5侧腰→0.85腹缝) — 鳍/尾按解剖站
      //           采样同一身体带, 鳍与身体同一pixel shader同一贴图
      // 动态域槽(vTexIdx≥uDynTexBase, 如鱼缸36物种fbx)的原生贴图UV不适用
      // 内置锦鲤分区语义(utag 0尾/1背/2胸/4身体/koi体带v∈[0,0.85]) — 钳位
      // clamp(vTexIdx-62,0,9)把全部动态槽钉死71槽+按koi分区映射原生UV
      // =错槽错模错色(注入缺位时"黑鱼/种类错乱")。own-domain判定后: 槽=自身,
      // UV=原生直采(u=fract, v=1-fract行序, 与扩展注入严格同源); utag/isBodyU
      // 强制关闭(防原生U误落koi身体区触发背面剔除=随机剔面破损)。
     int fsv=clamp(vTexIdx-62,0,9);
     int fishSlot=62+fsv;
     bool dynFishF = (vTexIdx >= uDynTexBase);
     if(dynFishF){ fsv = 0; fishSlot = clamp(vTexIdx, 0, 511); }
     float ufrac=frac(vUV.x);
     float utag=floor(vUV.x+1e-3);       // 0尾 1背 2胸 3二背/臀/腹 4身体
     bool isBodyU = (!dynFishF && utag>3.5&&utag<4.5);
     // 鳍/尾与身体同一贴图带同一采样 — "鳍带A/B独立带+鳍特判
     // 光照/鳍条/透光/渐隐全套旁路"会使鳍尾与身体颜色亮度域割裂。
     // 鳍=身体皮肤延伸膜, u=tag+解剖站t(finMembrane
     // 重写编码), 按解剖站采样身体同款皮肤带 → 同一pixel shader同一贴图
     float uB=0.5, vB=0.5;                // 解剖站采样坐标(块外custom色/暗化/PBR共用)
     float2 faSz = float2(0.0,0.0);               // 提升作用域 — 折射块slot保护/色散/风浪换算共用
     float2 slotMinV = float2(0.0,0.0), slotMaxV = float2(1.0,1.0);  // slot安全采样带 (块外折射钳制用)
     if(fishSlot>=0&&fishSlot<uAtlasCount){
      float4 fa=uAtlasUVs[fishSlot];
      float vy=clamp(vUV.y,0.0,1.0);
      if(dynFishF){                       // 动态槽(fbx原生UV): 直采(注入缺位回退)
          uB=clamp(frac(vUV.x),0.004,0.996);
          vB=clamp(1.0-frac(vUV.y),0.004,0.996);
       } else if(isBodyU){                 // 身体: 整圈绕轴v∈[0,0.875](背0/右腰0.219/腹0.4375/左腰0.656/背0.875)
           uB=ufrac; vB=vy*(0.874/0.875);  // vB=0.875会双线性混入贴图鳍带白行(y112起w≥0.875), 收缩到末身体行0.874防白线
       } else if(utag<0.5){                // 尾: uB=弦向(尾柄0.87→尾端0.995), vB=轮廓站
           float ufracK=clamp(ufrac/0.98,0.0,1.0);       // 轮廓0顶叶→1底叶
           uB=lerp(0.87,0.995,vy);
            vB=(fsv==5||fsv==6||fsv==9) ? lerp(0.58,0.24,ufracK)    // 水平月牙尾=体侧延伸(左腰→右腰)
                                          : lerp(0.41,0.04,ufracK);  // 竖尾背缘0.41(近背中线)→腹缘0.04(腹带)
       } else if(utag<1.5){                // 背鳍+二背: 背中线带(背色连续)
           uB=ufrac; vB=0.40+0.08*vy;
       } else if(utag<2.5){                // 胸鳍: 体侧中带(右腰域0.17-0.33)
           uB=ufrac; vB=0.17+0.16*vy;
       } else {                            // 臀/腹: 腹侧带(腹缝域)
           uB=ufrac; vB=0.05+0.10*vy;
       }
      float2 uvi=float2(clamp(uB,0.004,0.996), clamp(vB,0.004,0.996));
      faSz = fa.zw - fa.xy;
      slotMinV = fa.xy + faSz*0.002;
      slotMaxV = fa.zw - faSz*0.002;
      uv = lerp(fa.xy + faSz*0.004, fa.zw - faSz*0.004, uvi);
     }
     // 水面鱼per-pixel折射 — ①纹理微扭(atlas uv随波梯度偏移, 图案扭动)
     // ②焦散聚光(Laplacian波峰聚焦亮带) — VS只留平滑轮廓弯扭(去per-vertex风噪
     // 后无混叠), 像素级细节折射在此完成: 平滑无撕裂且扭曲清晰可见
     // ③风生微波windRipple(ps_render
     //   1:1全频, pert×kImg2Atlas严格换算=背景像素级同源) — 平静sim时鱼扭动≠0,
     //   与背景波光粼粼同步; ④slot边界保护(防邻slot重影隐患); ⑤色散折射
     //   (R/B通道分离采样, 真折射色散特征); ⑥风浪波峰焦散亮带(波光扫过鱼身)
     float rwCaust = 0.0;
     float rwGate = clamp(vWindDrv, 0.0, 1.0);
     float2 twOff = float2(0.0,0.0);
     float crestW = 0.0;
     if(rwGate > 0.001 && uRippleE.z > 0.5){
         float2 sUV = gl_FragCoord.xy / max(uScreenSize, float2(1.0,1.0));
         float stF = 0.006;
         float2 clR = float2(0.003, 0.997);
         float hC0 = uRippleHF.Sample(s0, clamp(sUV, clR, clR)).r;
         float hX1 = uRippleHF.Sample(s0, clamp(sUV + float2(stF, 0.0), clR, clR)).r;
         float hX0 = uRippleHF.Sample(s0, clamp(sUV - float2(stF, 0.0), clR, clR)).r;
         float hY1 = uRippleHF.Sample(s0, clamp(sUV + float2(0.0, stF), clR, clR)).r;
         float hY0 = uRippleHF.Sample(s0, clamp(sUV - float2(0.0, stF), clR, clR)).r;
         float2 gradW = float2(hX1 - hX0, hY1 - hY0);      // sim域波梯度(平滑)
         float lapW = (hX1 + hX0 + hY1 + hY0) * 0.25 - hC0;
         // 图案微扭限幅 — 波前陡峭处gradW尖峰→偏移逼近slot宽时同区atlas
         // 重复采样=扇面弧形层叠重影; 比例压缩封顶平滑无撕裂
         twOff = gradW * 1.6 * rwGate;
         // 风生微波(全频) — 背景iuv2=iuv+off×pert, 鱼屏上扭动像素=off×pert×
         // 图片像素 ⇒ atlas uv扭动=off×pert×imgPx/slotPx (textureSize严格换算,
         // 与背景像素级同源: 风浪大时鱼与背景扭曲同比放大)
         // windRipple语义域=图片UV(+v=下, dx11ripples同源), sUV=GL屏幕UV
         // (+y=上) → 喂函数前y翻转, 输出offset.y再翻回 — 否则波纹方向上下
         // 镜像(与背景水波传播方向相反)
         if(uRippleC.z > 1e-4){
             float3 wr = windRippleVec(float2(sUV.x, 1.0 - sUV.y),
                                     float3(uRippleC.xy, uRippleC.z), uRippleD);
             uint awF, ahF, aeF;
             uTextureAtlas.GetDimensions(awF, ahF, aeF);   // GL: textureSize(uTextureAtlas,0).xy
             float2 atlasSz = float2(awF, ahF);
             float slotPx = max(faSz.x * atlasSz.x, 8.0);
             float imgPx = max(uImgRect.z, 1.0);
             twOff += float2(wr.x, -wr.y) * uRippleB.y * (imgPx / slotPx) * rwGate;
             crestW = wr.z;
         }
         float twLen = length(twOff);
         if(twLen > 0.018) twOff *= 0.018 / twLen;
         // 鳍区全幅微扭保留(折射扭曲需清晰可见; 测试图"层叠"为多条鱼叠加
         //  非微扭伪影)
         rwCaust = clamp(lapW * 34.0, 0.0, 1.0) * rwGate;  // sim波峰聚焦焦散
         // 风浪波峰亮带 — slope>0=波峰面, 随windPhase推进扫过鱼身(波光流动);
         // 幅度∝pert(与背景specular同受折射滑条控制), 满风0.87×0.03×18≈0.47可见亮纹
         rwCaust += max(crestW, 0.0) * uRippleB.y * 18.0 * rwGate;
         rwCaust = clamp(rwCaust, 0.0, 1.0);
     }
     // slot边界保护 — twOff后钳回slot内缩0.002带 (鱼边缘像素
     // 基础uv距slot边仅0.004, +0.018微扭必越界采邻slot=扇面弧形层叠重影;
     // 2%slot宽冻结带位于鳍尖轮廓2px内, 视觉无感)
     uv = clamp(uv + twOff, slotMinV, slotMaxV);
     // 色散折射 — 真折射介质色散: 红光偏折<蓝光 → 扭曲边缘R/B分离彩虹边
     // (扭动<0.002 atlas uv时不色散省采样; ±12%分离, 18px扭动时≈2px彩边)
     float4 tc;
     {
         // 分页atlas — 鱼槽页号(越界防护fishSlot<0时层0)
         float fishPg = (fishSlot>=0 && fishSlot<uAtlasCount)
                        ? (float)uAtlasPages[fishSlot] : 0.0;
         float twLenD = length(twOff);
         if(twLenD > 0.002 && vAtlasColor != 0 && rwGate > 0.001){
             float2 uvR = clamp(uv - twOff * 0.12, slotMinV, slotMaxV);
             float2 uvBc = clamp(uv + twOff * 0.12, slotMinV, slotMaxV);
             float4 tcA = uTextureAtlas.Sample(s0, float3(uv, fishPg));
             tc = float4(uTextureAtlas.Sample(s0, float3(uvR, fishPg)).r, tcA.g,
                       uTextureAtlas.Sample(s0, float3(uvBc, fishPg)).b, tcA.a);
         } else {
             tc = uTextureAtlas.Sample(s0, float3(uv, fishPg));
         }
     }
     // 鱼缸: Lua注入钩子 — 皮肤直采覆盖入口(非分区UV的fbx原始皮肤
     // 贴图变体)。注入代码可覆盖tc(含twOff折射偏移重采样)/discard软件背面
     // 剔除(isBodyU对原始UV恒false=内置身体剔除不生效, 需注入自理)。
     // 作用域: tc/uv/twOff/slotMinV/slotMaxV/rwGate/rwCaust/uwDark/uwTint/
     // vUV/vType/vTexIdx/vAtlasColor/vSeed/vNormalTrueVS/uAtlasUVs/uTextureAtlas。
     // uwDark/uwTint 声明前移到钩子之前(纯读取) — 注入代码会引用两者,
     // 声明在钩子之后会致注入代码编译失败(mesh程序整体编译失败)。
     float uwDark = clamp(vWindDrv, 0.0, 1.0);
     float3 uwTint = lerp(float3(1.0,1.0,1.0), float3(0.22,0.34,0.46), uwDark);
     // @LUA_INJECT:fs_fish_skin
     // 身体区软件背面剔除(按片元真实视线向量判定, 与鱼缸fish.lua同构):
     // 鱼偏离屏心(内置相机C=2H广角)时真实视线含显著
     // xy分量, 恒定视轴(0,0,1)把正对相机的flank(法线z=−sinε<−0.02)误判背面整片
     // 剔除。T=片元→相机=(−wx,−wy,viewZ)(相机位于(0,0,cameraDist)); 屏心处
     // T≡(0,0,1)与恒定视轴语义一致。
     // (阈值放宽会致头端背面扇区透出成尖刺伪影, 极点区法线混杂必须严剔除;
     //  尾根白点=极点扇背景透出, 待极点几何错位方案另修)
     float3 toCamFish = normalize(float3(-vLocalPos.xy, vLocalPos.z));
     // 深背面剔除=零颜色+保留深度写入, 阈值-0.75(与鱼缸统一):
     // ①discard连深度丢→深度洞→垂直屏幕+弯曲时对面段内面暴露(穿模), 改
     // 零色写深(premultiplied src=0不变色)自遮挡完整; ②浅背面(-0.75~0)不剔
     // —法线残差(插值/变form修正二阶项)在临界带的误剔面写深反挡可见面
     // =特定角度穿模, 深度测试兜底浅背面, 薄片/弯曲flank/胸鳍
     // 摆动面(±0.6~0.7)永不误剔, 仅深背面(端面/远侧壁<-0.75)保留过度绘制优化
     if(isBodyU && dot(normalize(vNormalTrueVS), toCamFish) < -0.75){
         fragSet(float4(0.0,0.0,0.0,0.0));
         return;
     }
     // 不做鳍膜双面受光旁路补偿 — 光照全部在pbrShadeMesh内vNormalVS双面
     // 翻转完成; 鳍特判分支会使鳍尾与身体显示效果不一致, 统一走身体同一光照路径
     float3 body=tc.rgb;
     // 解剖站(背中线居中布局): el=cos(2π·vB/0.875) ∈[-1背中线,+1腹缝],
     // vb=(1+el)/2 与仰角vb(0背0.5侧1腹)同语义(vB0.4375背中线→vb0) —
     // 身体/鳍/尾带采样统一, 腹缝两侧连续, 左右flank各占vB半幅=贴图异纹
     float vb=(1.0+cos(vB/0.875*6.28318))*0.5;
     float koiBlobMask = 0.0;             // 绯盘掩码: 环境光保底对红斑豁免(贴图+自定义色两模式共用)
     float koiInkMask = 0.0;              // 墨斑掩码(#2072) — 环境光保底全豁免(保纯黑, 见fsv2块)
     float koiEyeMask = 1.0;              // 眼盘掩码 — 环境光保底豁免(防纯黑眼被提亮成灰团)
     // 3D眼盘(全鱼种共用mesh眼凸点): 模型绑定空间(未缩放)球面距离场 —
     // 眼点=mesh眼凸点(±0.02654,-0.01281,-0.17511), 半径0.0055
     // 免疫头部UV极点畸变("眼碎片")且各物种kFishScale缩放零影响(未缩放空间)
     float bestEye = 9.0;
     bool finFragF = (vFishFin > 0.45) || (utag < 3.5);   // 鳍/尾段(眼绘制排除, 块外全局)
     if(isBodyU && !finFragF){
         float3 eC0 = float3((vMeshPos.x >= 0.0 ? 1.0 : -1.0)*0.02654, -0.01281, -0.17511);
         bestEye = distance(vMeshPos, eC0) / 0.0055;   // 眼半径相对0.0055归一
         koiEyeMask = smoothstep(0.90, 1.50, bestEye);
     }
     // 红锦鲤(shader内worley+perlin整张贴图域白底红斑):
     // 噪声域=圆柱面3D (cosθ,sinθ,uB·kz) — 跨背/腹缝连续, 左右flank采样点
     // 不同=天然不对称, 每条鱼seed偏移域各不相同; F1距离场+perlin边界扰动=
     // 边缘圆润有机大斑块; 背侧权重(el)/头区加密/头前恒红(禁头白)/尾段稀疏
     // (禁头白尾红)/鳍尾纯白; 约10%全身红(鳍也红). 自定义色模式下斑染用户色.
     if(fsv==2){
         uint h = (uint)(vSeed * 1048576.0);
         h ^= h >> 16; h *= 2246822519u; h ^= h >> 13;
         h *= 3266489917u; h ^= h >> 16;
         float blobK = 0.0;
         bool koiFull = (h & 255u) < 26u;   // 10%全身红
         bool finFrag = (vFishFin > 0.45) || (utag < 3.5);
         if(koiFull){
             blobK = 1.0;
         } else if(isBodyU && !finFrag){
             float thK = vB / 0.875 * 6.28318;
             float3 sOff = float3((float)(h & 255u), (float)((h>>8) & 255u),
                              (float)((h>>16) & 255u)) / 255.0 * 9.73;
             // 红斑=背扇区局部展开2D域worley:
             // thK∈[π±1.82]背带线性展开成sect∈[0,1], worley细胞
             // 只在背带内随机 → 红斑中心恒在正背; 带外(腹/侧下)backW=0必白。
             // 轴3.2格/体长, 带宽0.55格; 红盘直径由thQ控制且<细胞格距
             // (0.48+edge<0.5恒离散 — 提thQ会让相邻红盘越过Voronoi边界
             // 融合成链状长条)。
             // backW带缘陡降(0.70,0.90)=中心偏缘的红斑整体淡出而非
             // 半斑偏移(红斑视觉中心恒贴背中线)。
             // 缝在腹带外不跨缝; 左右flank带内坐标异值=天然不对称。
             float sect = (thK - 3.14159 + 1.949) / 3.898;
             float backW = 1.0 - smoothstep(0.70, 0.90, abs(sect - 0.5) * 2.0);
             float3 P = float3(uB * 3.2, sect * 0.55, 0.37) + sOff;
             float F1 = koiWorleyF1(P);
             float pb = perlin3D(P*2.0 + sOff.yzx*1.37);        // 边界有机扰动
             // ★#2072(风主#9366): 高频perlin阈值侵蚀±22% — 红盘边界不规则+
             // 局部碎化(幅度介于旧红斑0%与墨斑±45%之间, 频率4.3=7.3%体长波长,
             // 介于旧红15.6%与墨3.6%之间); E[红斑面积占比]不变(0.2047≈0.2041
             // 仿真实测, 墨斑覆盖率锚点稳定)
             float pb3r = perlin3D(P * 4.3 + sOff.zxy * 2.11);
             float dW = F1 + pb * 0.08;
             float elB = -cos(thK);             // 背中线布局: vB0.4375=背→cos=-1, 取负后+1=背
             // 阈值: thQ0.48(0.48+edge<0.5恒离散)×背中加权(0.75下限)×侵蚀调制。
             float thQ = (0.48 - 0.02*smoothstep(0.70, 0.96, uB))
                         * (0.75 + 0.25*smoothstep(-0.10, 0.75, elB)) * backW;
             thQ *= 1.0 + 0.22 * pb3r;
             float edge = 0.0086 + 0.0049*abs(pb);              // 细胞壁厚(窄=边界锐)
             blobK = 1.0 - smoothstep(thQ - edge, thQ + edge, dW);
             // 不做头斑 — 红斑全由worley场+保底斑(禁全白)承担。
         }
         // 眼豁免(3D球): 红斑不盖眼盘
         blobK *= smoothstep(1.05, 1.28, bestEye);
         // 背中段保底斑(禁全白): 每鱼背侧固定一块红斑(位置随seed偏移)
         // — worley随机下偶发全白鱼的兜底; 并入blobK后与红斑同链
         if(isBodyU && !finFrag){
             float bOff = (float)((h >> 5) & 31u) / 31.0 - 0.5;
             float bOff2 = (float)((h >> 11) & 31u) / 31.0 - 0.5;
             // 保底斑块径0.16/0.12与大红斑协调(防相对过小失去兜底观感)
             float duP = (uB - (0.30 + bOff*0.20)) / 0.16;
             float dvP = (vB - (0.40 + bOff2*0.06)) / 0.12;
             float midP = 1.0 - smoothstep(0.80, 1.02, length(float2(duP, dvP)));
             blobK = max(blobK, midP * 0.95);
         }
         koiBlobMask = blobK;
         // 绯盘无条件画纯红: 贴图模式=红锦鲤; 自定义色模式经下方hue旋转=
         // 斑精确变用户色相(只改变红斑的红色部分), 白底低饱和免疫
         body = lerp(body, float3(1.0, 0.0, 0.0), blobK);
         // ★#2072(风主#9356~#9362~#9364~#9384): 墨斑 — 20%鱼叠加纯黑斑, 总面积=
         // 红斑面积10~50%(每鱼随机inkC, 按红斑面积占比0.204标定), 墨斑独立
         // 分布于鱼体(白底/红斑上任意处, 不限制在红斑内=风主#9362)。
         // ★#9384: 全身红(koiFull)禁墨 — 全红鱼不出现黑斑, 墨仅红白个体。
         // perlin双频(风主#9364): 低频pb2扰动斑块位置+边界, 高频pb3调制阈值
         // ±45% → 边界不规则+侵蚀碎化(细碎)。独立worley域(sOff2+31.7与红斑
         // 场解耦, 频率x2=轴6.4格/体长, z=0.74远离红斑0.37平面)。
         // h2/h3=二次/三次murmur散列 — 门限位/覆盖率位/域偏移位与红斑h各
         // 字段解耦(乘法散列低bit相关, 单次散列复用h字节会偏置墨鱼斑纹相位)。
         // 阈值按数值仿真标定(temp/ink_calib7.py精确移植本块数学)。
         uint h2 = h * 2654435761u;
         h2 ^= h2 >> 16; h2 *= 2246822519u; h2 ^= h2 >> 13;
         h2 *= 3266489917u; h2 ^= h2 >> 16;
         if((h2 & 255u) < 51u && !koiFull && isBodyU && !finFrag){
             // 51/256≈20%有墨; 全身红禁墨(#9384); 身体域(鳍白)
             float inkC = 0.10 + 0.40 * (float)((h2 >> 8) & 255u) / 255.0;
             uint h3 = h2 * 2654435761u;
             h3 ^= h3 >> 16; h3 *= 2246822519u; h3 ^= h3 >> 13;
             h3 *= 3266489917u; h3 ^= h3 >> 16;
             float3 sOff2 = float3((float)(h3 & 255u), (float)((h3 >> 8) & 255u),
                               (float)((h3 >> 16) & 255u)) / 255.0 * 9.73 + 31.7;
             float thK2 = vB / 0.875 * 6.28318;
             float sect2 = (thK2 - 3.14159 + 1.949) / 3.898;
             float3 P2 = float3(uB * 6.4, sect2 * 1.1, 0.74) + sOff2;
             float pb2 = perlin3D(P2 * 2.0 + sOff2.yzx * 1.37);  // 低频: 斑块位置/边界有机扰动
             float pb3 = perlin3D(P2 * 4.3 + sOff2.zxy * 2.11);  // 高频: 阈值侵蚀→不规则+碎化
             float dW2 = koiWorleyF1(P2) + pb2 * 0.10;
             float edge2 = 0.0086 + 0.0049 * abs(pb2);
             // 红斑同构权重(背扇区带/背中加权/尾段收缩)×kB — 墨聚背带域,
             // 与红斑分布同构(昭和三色墨盘区), E[墨面积]=inkC×红斑面积占比
             float elB2 = -cos(thK2);
             float backW2 = 1.0 - smoothstep(0.70, 0.90, abs(sect2 - 0.5) * 2.0);
             float thQ2 = (0.48 - 0.02 * smoothstep(0.70, 0.96, uB))
                        * (0.75 + 0.25 * smoothstep(-0.10, 0.75, elB2)) * backW2;
             float thB = (0.35 + inkC * (1.56 - 1.12 * inkC)) * thQ2;
             thB *= 1.0 + 0.45 * pb3;   // ±45%局部阈值侵蚀 — 边界不规则+斑块碎化
             // 纯黑(与纯黑眼球同色0.020): hue旋转s≈0免疫(自定义色模式墨保黑),
             // PBR下黑反照率仅余湿高光; 独立斑→眼豁免显式(不再继承blobK)
             koiInkMask = (1.0 - smoothstep(thB - edge2, thB + edge2, dW2))
                        * smoothstep(1.05, 1.28, bestEye);
             body = lerp(body, float3(0.020, 0.020, 0.025), koiInkMask);
         }
     }
     // 鱼缸动态槽段豁免本内置分支(自定义颜色只改贴图色相) —
     // 鱼缸扩展在fs_fish_skin注入内自理hue旋转贴图采样(原彩纸屑随机色
     // 同构(rgb2hsv, #2549已原生内联fs_particle_mesh), 本分支的vColor.rgb×亮度平色调制会把贴图结构压成单色=
     // 顶点色观感。
     // extFishDom=通用own-domain判定(vType==6u行为域 && vTexIdx≥
     // uDynTexBase动态域, 与registry/VS own-domain协议严格同源): 扩展自有
     // 槽段接管着色(零硬编码ID, 任意数量动态鱼类型通用); 内置鱼群62-71槽
     // 不受影响(>=uDynTexBase恒假)保持绯盘/内置自定义色原生路径。
     bool extFishDom = (vType == 6u && vTexIdx >= uDynTexBase);
     if(vAtlasColor == 0 && !extFishDom){
         // 自定义色=fs_fish_skin注入同构hue旋转(只改贴图色相):
         // 饱和度/明度全保留(皮肤纹理/暗线结构不丢; vColor×亮度tint对白底
         // 贴图会过曝+低sat淡色=纯白/失效观感), 白底低饱和像素hsv语义
         // 自动免疫(白肚保白); 红锦鲤绯盘(纯红高饱和)旋转=精确用户色。
         float3 cU = max(vColor.rgb, float3(0.0,0.0,0.0));
         float mxU = max(cU.r, max(cU.g, cU.b));
         float mnU = min(cU.r, min(cU.g, cU.b));
         if(mxU - mnU > 1e-4 && mxU > 1e-4){
             // 只改变色相 — 红锦鲤仅红斑红色部分变色, 白底
             // 低饱和像素hsv语义自动免疫(白肚保白), 饱和度/明度全保留
             float3 hsvU = rgb2hsv(body);
             hsvU.x = rgb2hsv(cU).x;                        // 用户色相精确替换
             hsvU.y = clamp(hsvU.y * 1.12, 0.0, 1.0);       // 微增饱和补偿旋转损耗
             body = hsv2rgb(hsvU);
         }
     }
     // 皮肤微纹理(幅度0.955-1.045 防塑料感)
     // 不做鳍条放射纹/鳍膜透光地板等程序化旁路 — 与身体纹理叠加会割裂;
     // 鳍采样身体带皮肤后明暗与身体完全同源; 微纹理坐标同步uB/vB连续。
     // micro纹理身体420/260频率为全uv设计, 鳍区uB域窄(背鳍仅0.13宽)重复少
     // =大块斑驳脏污感; 鳍区坐标×3.3细化=均匀细颗粒(灰噪质感保留, 斑块消除)
     float2 mUVs = isBodyU ? float2(uB*420.0, vB*260.0) : float2(uB*1400.0, vB*860.0);
     float micro = frac(sin(dot(floor(mUVs), float2(12.9898,78.233)))*43758.5453);
     body *= 0.955 + 0.09*micro;
     // 腹缘暗化(白腹在浅背景不可见=剪影幻觉) — 按
     // vb解剖站(身体/臀鳍/腹鳍/尾下叶腹侧统一暗化, 鳍与身体form-shadow连续)
     body *= 1.0 - 0.18 * smoothstep(0.80, 1.0, vb);
     // 水下暗化(水面范围鱼渲染在水波下方)走albedo染色路径 —
     // 乘在PBR输出之后会把光照结果一并压缩, 光照强度滑条响应被压到约减半;
     // 基底先染色, NdotL/specular在染色基底上全额响应 → 滑条灵敏度正常,
     // 观感仍是水下青蓝暗。
     body *= uwTint;
     // PBR光照: 物种统一湿皮肤(rough0.30/spec0.18 全鱼类同量级湿亮)
     // normalFreq取30(参照昆虫翅脉密度35-55, 全uv域30 tile) — 值0会使
     // tileScale=0 → perlinUV=常数(全表面同一法线扰动=法线贴图视效为零);
     // normalStrength由UI滑条per-emitter覆盖, 调用方传0不影响。
     // extFishDom(鱼缸动态槽段)在自定义色模式(vAtlasColor==0,
     // 合法用户色相经VS商品同源hsl2rgb路径)同样保持湿鱼鳞PBR —
     // 否则自定义色下落入通用(rough0.66/spec0.06)=干塑料鱼观感。
     if(vAtlasColor != 0 || extFishDom){
      float fishRough = 0.22f;                 // 全鱼珠光鳞片增强
      float fishSpec  = 0.32f;
      float fishMetal = 0.0f;
      if(fsv == 3){
       // 金锦鲤(fsv3)黄金金属质感: metallic 0.30(高金属=漫反射被吃光只剩暗金;
       // 0.30保留金色漫反射)+rough0.16宽叶高光面
       // +spec1.30强金光 — 金光增艳/提亮在PBR后加(见下方fsv3块)
       fishRough = 0.16f;
       fishSpec  = 1.30f;
       fishMetal = 0.30f;
      }
      if(vb < 0.28f) fishSpec *= smoothstep(0.04f, 0.28f, vb);
      body = pbrShadeMesh(body, float2(uB, vB), vSeed, 30.0, 1.0, fishRough, fishMetal, fishSpec);
      if(fsv == 3){
       // 金光增艳(乘性, 不破坏光照系数0全黑): 金黄饱和提升 — 背部(金)更浓,
       // 腹部(白)受抑制避免污染(腹白加权)
       float goldW = 1.0 - 0.55*smoothstep(0.62, 0.92, vb);
       body *= lerp(float3(1.0,1.0,1.0), float3(1.26, 1.10, 0.80), goldW);
      }
     } else {
      body = pbrShadeMesh(body, float2(uB, vB), vSeed, 30.0, 1.0, 0.66, 0.0, 0.06);
     }
     // 环境光保底(防暗部箭头马赛克) — 乘lightGate
     // (光照和环境光系数都=0必须全黑! 硬编码恒定亮度与光照参数无关;
     // pbrShadeMesh内部ambientColor已乘ambCoef双保险)
     float lightGate = clamp(clamp(vEmLight.z, 0.0, 1.0) + clamp(vEmLight.w, 0.0, 1.0), 0.0, 1.0);
     float lumF = dot(body, float3(0.333,0.333,0.333));
     // 阴影区提升0.38/1.4(防下方flank阴影带融黑背景=胸鳍脱离感;
     // 深色底提升过弱时阴影带被吞进背景)
     // 提升项按tc.rgb(白底物种=纯白)平推阴影区 — 深绯盘PBR后低亮度
     // 会被白光洗成粉; 绯盘掩码豁免85%提升(保阴影带轮廓提升语义,
     // 斑块保深绯饱和度); 墨斑(#2072)全豁免 — 纯黑被白光平推洗灰
     body += tc.rgb * uwTint * max(0.0f, 0.38f - lumF) * 1.4f * lightGate
           * (1.0f - 0.85f * koiBlobMask) * koiEyeMask * (1.0f - koiInkMask);
     // 菲涅尔湿滑边缘光(水生动物湿皮肤) — 同受lightGate门控
     // (尾柄/鳍根掠射暗侧融合"细尾柄"观感改善, 湿皮肤反光)
     float fres = pow(1.0 - clamp(vRim, 0.0, 1.0), 3.0);
     body += uwTint * float3(0.16,0.20,0.26) * fres * 0.30 * lightGate;
     body += uwTint * float3(0.10,0.13,0.17) * fres * 0.35 * lightGate;
     // 水下加色+焦散(暗化已前移albedo, 此处只做加色/焦散聚光)
     if(uwDark>0.001){
      body+=float3(0.02,0.05,0.07)*uwDark;
      // 焦散聚光亮带(水下视觉核心特征, 随波流动)
      if(rwCaust > 0.0){
       body *= 1.0 + rwCaust * 1.1;
       body += float3(0.10,0.14,0.18) * rwCaust * 0.6;
      }
     }
     // 3D眼盘矢量绘制(全鱼种; PBR/水下暗化之后=最终色层): 暗眶+纯黑眼球
     // +左上前方高光 — 免疫头部UV畸变与光照压暗
     if(isBodyU && !finFragF && bestEye < 1.32){
         float3 eC = float3((vMeshPos.x >= 0.0 ? 1.0 : -1.0)*0.02654, -0.01281, -0.17511);
         float sockM = (1.0 - smoothstep(0.94, 1.32, bestEye)) * smoothstep(0.80, 0.94, bestEye);
         body *= 1.0 - sockM * 0.22;                               // 暗眶
         float eyeBall = 1.0 - smoothstep(0.86, 0.96, bestEye);
         body = lerp(body, float3(0.020, 0.020, 0.025), eyeBall);     // 纯黑眼球
         float3 hlP = eC + float3((vMeshPos.x >= 0.0 ? 1.0 : -1.0)*(-0.0016), 0.0020, -0.0016);
         float hlM = 1.0 - smoothstep(0.18, 0.58, distance(vMeshPos, hlP)/0.0055);
         body = lerp(body, float3(0.95, 0.95, 0.96), hlM);            // 高亮高光(不可压暗)
     }
     // 不做鳍尖渐隐/鳍区alpha旁路 — 身体/鳍/尾统一alpha路径(同一pixel shader)
     float a=tc.a*vColor.a*endFade*atmosW;
     body *= uWeatherLight; // 鱼×昼夜/天气光照 (#10077 出口统一 — PBR/保底/
                            // 菲涅尔/焦散/眼盘全量, 夜里整体随场景变暗)
     if(a<0.005)discard;
     if(vGlow>0.01){ body+=tc.rgb*vGlow*0.35*(0.75+0.25*sin(uTime*3.0+vSeed*6.28)); }
     // 群鱼半透明暂停 — 半透明pass二次绘制同深度=z-fighting竖条纹
     // if(fsv>=5) a*=0.86;
     fragSet(float4(body*a,a));
     return;
    }
