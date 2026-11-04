        if(type==6u){
            // 静止位姿分鳍(缩放/行波之前). 现行fish2只剩utag0尾与utag4其余,
            // 背鳍=脊柱上方薄片, 胸鳍=体侧外伸, 臀鳍=腹下薄片.
            if(meshInfo[ti].w == 0){
                if(muv.x < 1.0)
                    vFishFin = 1.0;
                else if(abs(mpos.x) > 0.040 && mpos.z > -0.16 && mpos.z < -0.05)
                    vFishFin = 1.0;
                else if(mpos.y > 0.050 && mpos.z > -0.06 && mpos.z < 0.08)
                    vFishFin = 1.0;
                else if(mpos.y < -0.072 && mpos.z > -0.12 && mpos.z < 0.10)
                    vFishFin = 1.0;
            }
            // 内置鱼群: 单chunk霓虹脂鲤mesh. 摆尾/胸鳍/弯曲按体轴几何做, 不按UV分区.
            // 渲染系: 头=-Z, X=左右, Y=背腹
            // 全物种共享单chunk基础mesh(fish_mesh_data.h, 原小鱼群素材提取),
            //        物种体型差异=程序化皮肤+kFishScale非均匀缩放(缩放/拉长/加宽/压扁)
            int fsv = clamp((int)texIdxF-62, 0, 9);   // int索引(下方数组下标必须整型)
            // --- 物种体型morph: kFishScale=(sx,sy,sz) per渲染物种 ---
            // 0小鱼(1.05,1.00,1.65)=大鱼同长宽比(瘦长化;
            // fullLenF自动补偿渲染全长不变=小鱼仍为基准尺寸1)
            // / 1大鱼(1.05,1.00,1.65) / 2,3锦鲤(1.45,1.15,1.42)放大加宽
            // / 4鲑鱼(0.92,1.05,1.85)放大拉长; 5-9=对应鱼群槽位(dup, 旧存档兼容)
            // morph仅对**内置单chunk基础mesh**(meshInfo.w==0)生效 —
            // 该表为内置鱼的体型标定; uvRaw外部mesh(fbx原生几何, fitLength
            // 归一化自持真实比例, 如鱼缸36物种)再叠内置物种非均匀缩放=语义错误
            // (fsvS按texIdx钳9恒取鲑鱼(0.92,1.05,1.85)→净×1.85体长拉伸)。
            // 尺寸链: uvRaw跳过morph后mesh全长=fitLength原值(0.432), 下方
            // sizeMul=(spScale×1.75)/fullLenF(满长表0.799=0.432×1.85) ⇒
            // 有效系数=0.432×spScale×1.75(与外部素材sizeK标定分母一致, 分辨率
            // 无关厘米比例直达成; 示例鲑鱼=0.432×4.00×1.75=3.024)
            static const float3 kFishScale[10]={
                float3(1.05,1.00,1.65), float3(1.05,1.00,1.65), float3(1.45,1.15,1.42),
                float3(1.45,1.15,1.42), float3(0.92,1.05,1.85),
                float3(1.05,1.00,1.65), float3(1.05,1.00,1.65), float3(1.45,1.15,1.42),
                float3(0.92,1.05,1.85), float3(0.92,1.05,1.85)};
            if(meshInfo[ti].w == 0){
                // 在此快照未缩放绑定空间位置(kFishScale/变形/roll/世界朝向前)
                // — FS 3D眼绘制用(眼点实测坐标=本空间)
                vMeshPos = mpos;
                float3 fs3 = kFishScale[fsv];
                mpos *= fs3;
                mnor = normalize(float3(mnor.x/fs3.x, mnor.y/fs3.y, mnor.z/fs3.z));
            }
            float phaseF = frac(seed * 0.013) * 6.2832;
            static const float swimHzTab[10]={3.0,1.8,1.4,1.4,2.0, 3.2,2.2,1.5,2.2,2.0};
            float swimHz = swimHzTab[fsv];
            {
                // 锁定变体: 面板 vfxA=尾摆频率Hz override (与昆虫/鸟同门控 extraParams.z>0.5)
                int emIdFs = (int)pdF(base+21);
                if(emIdFs >= 0 && emIdFs < uEmitterWindCount){
                    if(emitters[emIdFs].extraParams.z > 0.5)
                        swimHz = emitters[emIdFs].velParams.w;
                }
            }
            bool glideFish = (swimHz < 0.02);       // 0=定帧展示外形(auto-test用)
            // 相位=CS swimPhase积分; beatE=速比×转弯/逃离/掉头(rotation.y)
            float swimPhase = pdF(base+23);
            float beatE = clamp(pdF(base+9), 0.0, 1.9);
            pitch = 0.0;   // base+9已是beatE, 通用pitch必须清零
            // 体轴动画: 内置霓虹脂鲤与鱼缸uvRaw共用. uvRaw已归一化到全长0.432, 不叠kFishScale.
            {
                bool rawFish = (meshInfo[ti].w != 0);
                float3 fsA = rawFish ? float3(1.0,1.0,1.0) : kFishScale[fsv];
                float sx = fsA.x, sy = fsA.y, sz = fsA.z;
                // soft 0.90, 标定sway 0.85. 内置面板vfxB默认0.60; 鱼缸用发射器vfxB(1=标定).
                float softV = 0.90;
                // 胸鳍摆动幅度×2 — 1.2→2.4
                float pectAmpV = lerp(0.26, 0.55, softV) * 2.4;
                float effSwayV = min(clamp(uTypeVfx[6].y, 0.0, 1.5) * (0.85 / 0.60), 1.50);
                if(rawFish){
                    effSwayV = 0.85;
                    int emSw = (int)pdF(base+21);
                    if(emSw >= 0 && emSw < uEmitterWindCount)
                        effSwayV = clamp(emitters[emSw].velParams.y, 0.0, 1.5) * 0.85;
                }
                // 所有鱼摆尾幅度减半 — 标定层×0.5(内置/鱼缸全鱼;
                // 不动vfxB「尾摆幅度」参数默认值与滑条语义, ampFrac/dAmpT同步=法线一致)
                effSwayV *= 0.5;
                // 悬停微摆 / 巡航 / 冲刺急转(beatE→1.9)满档
                float envT = lerp(0.16, 0.81, smoothstep(0.12, 1.25, beatE))
                           * (1.0 + smoothstep(1.05, 1.90, beatE));
                float ph0T = swimPhase + phaseF;
                // 体轴: 吻端zLo → 尾尖zHi. 系数是未缩放mesh, 乘物种缩放
                float zLo = -0.216 * sz;
                float zHi =  0.216 * sz;
                float zSp = max(zHi - zLo, 0.01);
                float pedZ = 0.118358 * sz;   // 尾鳍前缘, 与身体同一条行波
                if(!glideFish){
                    float tT = clamp((mpos.z - zLo) / zSp, 0.0, 1.0);
                    float3 opos = mpos;
                    float pedT = clamp((pedZ - zLo) / zSp, 0.0, 1.0);
                    float tGn = max(0.0, (tT - pedT) / max(1.0 - pedT, 1e-3));
                    // 屏上体长 Lpx=size*spScale*1.75*screenScale (size=10@1080:
                    // 小鱼≈18px 大鱼≈53px 鲑≈70px 锦鲤≈88px).
                    // 摆动集中在尾段: 巡航尾尖半幅0.18L, 体中约0.04L
                    float burstW = smoothstep(1.05, 1.70, beatE);
                    float ampPowV = lerp(2.40, 1.90, burstW);
                    float effort = lerp(0.35, 1.0, smoothstep(0.15, 0.85, beatE));
                    float aHead = 0.008;
                    float aTail = lerp(0.18, 0.26, burstW);
                    float ampFrac = (aHead + (aTail - aHead) * pow(max(tT, 1e-4), ampPowV))
                                  * effort * (effSwayV / 0.85);
                    float ampT = ampFrac * zSp;
                    float kWaveV = lerp(3.20, 3.80, burstW);
                    float phT = ph0T - tT * kWaveV - softV * tGn * 0.65;
                    mpos.x += sin(phT) * ampT;
                    mpos.z -= (0.025 / (sz * sz)) * (ampT * kWaveV) * (ampT * kWaveV)
                            * max(mpos.z - zLo, 0.0);
                    // 行波弯曲法线同步(小变形线性): 位移场u=(dx(z),0,·) →
                    // n'=(nx,ny,nz−nx·dx/dz)。弯曲使真实表面法线随波斜率偏转
                    // (尾段±35°), 直体法线令FS背面剔除误判=弯曲侧身体三角形
                    // 穿模消失(弯曲越大越明显)。mnorTrue快照与转弯弯曲/heading/
                    // camPitch旋转链自动继承 — 内置鱼+鱼缸(uvRaw)同路径全覆盖
                    float dPhT = -(kWaveV + softV * 0.65
                                  * ((tT > pedT) ? 1.0 / max(1.0 - pedT, 1e-3) : 0.0)) / zSp;
                    float dAmpT = (aTail - aHead) * ampPowV
                                * pow(max(tT, 1e-4), max(ampPowV - 1.0, 0.0))
                                * effort * (effSwayV / 0.85);
                    float dxdzT = cos(phT) * dPhT * ampT + sin(phT) * dAmpT;
                    mnor = normalize(float3(mnor.x, mnor.y, mnor.z - mnor.x * dxdzT));
                    // 胸鳍: 体侧外伸的低位鳍, 绕鳍根拍. 窗用变形前坐标.
                    // 窗口系数=内置霓虹脂鲤单chunk mesh标定, 仅对
                    // meshInfo.w==0生效 — 鱼缸uvRaw(36物种fbx)鳍几何千差万别
                    // (pectZ跨[-0.151,+0.002]/pectX0.043~0.144/鳍y中心-0.05~0),
                    // 硬编码窗大量脱靶=胸鳍摆动失效; uvRaw的per物种窗口拍动由
                    // fish.lua注入vs_type_deform承载(tankAnim aP1=活体AABB标定)。
                    if(meshInfo[ti].w == 0){
                    float pectZ0 = -0.130 * sz;
                    float pectZ1 = -0.078 * sz;
                    float bodyHW = 0.036 * sx;
                    float pectX = 0.0973 * sx;
                    float rootT = min(bodyHW * 1.05 + 0.004 * sx, 0.80 * pectX);
                    float zwT = smoothstep(pectZ0 - 0.009 * sz, pectZ0 + 0.009 * sz, opos.z)
                              * (1.0 - smoothstep(pectZ1 - 0.009 * sz, pectZ1 + 0.009 * sz, opos.z));
                    float xwT = smoothstep(rootT, rootT + 0.06 * pectX, abs(opos.x));
                    float ywT = 1.0 - smoothstep(-0.030 * sy, -0.018 * sy, opos.y);
                    float finW = zwT * xwT * ywT;
                    if(finW > 0.001){
                        float sideT = (opos.x >= 0.0) ? 1.0 : -1.0;
                        float foldT = smoothstep(0.55, 1.45, beatE);   // 加速贴身
                        // 倍率25/21(=旧写法5.0/4.2, 分母21)必须整除CS swimPhase
                        // 回绕周期2π×21(f5_tail_slots) — 否则回绕点鳍相位跳变
                        // 2π×4/21(68.6°)=每尾摆周期一次跳变(#2585, idle慢摆最显眼)
                        float flT = sin(ph0T * (25.0 / 21.0) + ((sideT > 0.0) ? 0.0 : 3.14159));
                        float ampPT = pectAmpV * (0.34 + 0.46 * envT) * lerp(1.0, 0.22, foldT);
                        float aR = flT * ampPT;
                        float cxC = sideT * rootT;
                        float cyC = -0.050 * sy;
                        float czC = (pectZ0 + pectZ1) * 0.5;
                        // 绕Y前后划(俯视可见) + 绕Z上下拍(侧视可见)
                        float cY = cos(aR), sY = sin(aR);
                        float dx = mpos.x - cxC;
                        float dz = mpos.z - czC;
                        float x1 = cY * dx + sY * dz;
                        float z1 = -sY * dx + cY * dz;
                        float aZ = aR * 0.55;
                        float cZ = cos(aZ), sZ = sin(aZ);
                        float py2 = mpos.y - cyC;
                        float x2 = cZ * x1 - sZ * py2;
                        float y2 = sZ * x1 + cZ * py2;
                        float foldK = 1.0 - 0.55 * foldT;
                        mpos.x = lerp(mpos.x, cxC + x2 * foldK, finW);
                        mpos.y = lerp(mpos.y, y2 + cyC, finW);
                        mpos.z = lerp(mpos.z, z1 + czC, finW);
                        // 胸鳍拍动法线同步(绕Y aR后绕Z aZ, 按finW混合) — 旋转±25°
                        // 不改法线=特定角度(垂直屏幕)剔除误判=鳍面缺色穿模
                        float pnx1 = cY * mnor.x + sY * mnor.z;
                        float pnz1 = -sY * mnor.x + cY * mnor.z;
                        float pnx2 = cZ * pnx1 - sZ * mnor.y;
                        float pny2 = sZ * pnx1 + cZ * mnor.y;
                        float3 pnP = lerp(mnor, float3(pnx2, pny2, pnz1), finW);
                        mnor = normalize(pnP);
                    }
                    // 霓虹脂鲤腹鳍=
                    // 腹下成对突起(mesh实测 z∈[-0.048,-0.006], 悬垂y<-0.088低于
                    // 腹底≈-0.080, |x|≤0.021, 前于臀鳍z≈+0.036)。窗=⑥b长腹丝同款
                    // 四重窗(z窗×x窗内缘渐入×腹线门=体顶点恒静止); 旋转与上方胸鳍
                    // 同构(绕Y前后划+绕Z×0.55上下拍+fold+法线同步), 0.5×幅度。
                    {
                        float zwP3 = smoothstep(-0.054 * sz, -0.045 * sz, opos.z)
                                   * (1.0 - smoothstep(-0.009 * sz, -0.003 * sz,
                                                       opos.z));
                        float xwP3 = smoothstep(0.021 * sx * 0.25,
                                                0.021 * sx * 0.55, abs(opos.x))
                                   * (1.0 - smoothstep(0.021 * sx * 1.02,
                                                       0.021 * sx * 1.02 + 0.005,
                                                       abs(opos.x)));
                        float outP3 = smoothstep(-0.076 * sy, -0.092 * sy, opos.y);
                        float finP3 = zwP3 * xwP3 * outP3;
                        if(finP3 > 0.001){
                            float sideP3 = (opos.x >= 0.0) ? 1.0 : -1.0;
                            float foldP3 = smoothstep(0.55, 1.45, beatE);
                            float flP3 = sin(ph0T * (25.0 / 21.0)
                                             + ((sideP3 > 0.0) ? 0.0 : 3.14159));
                            float ampP3 = pectAmpV * 0.5 * (0.34 + 0.46 * envT)
                                        * lerp(1.0, 0.22, foldP3);
                            float aR3 = flP3 * ampP3;
                            float cxC3 = sideP3 * 0.021 * sx * 0.4;  // 鳍根中外缘
                            float cyC3 = -0.080 * sy;                // 鳍根高度=腹缘
                            float czC3 = -0.026 * sz;                // 鳍z中心
                            float cY3 = cos(aR3), sY3 = sin(aR3);
                            float dx3 = mpos.x - cxC3;
                            float dz3 = mpos.z - czC3;
                            float x1_3 = cY3 * dx3 + sY3 * dz3;
                            float z1_3 = -sY3 * dx3 + cY3 * dz3;
                            float aZ3 = aR3 * 0.55;
                            float cZ3 = cos(aZ3), sZ3 = sin(aZ3);
                            float py3 = mpos.y - cyC3;
                            float x2_3 = cZ3 * x1_3 - sZ3 * py3;
                            float y2_3 = sZ3 * x1_3 + cZ3 * py3;
                            float foldK3 = 1.0 - 0.55 * foldP3;
                            mpos.x = lerp(mpos.x, cxC3 + x2_3 * foldK3, finP3);
                            mpos.y = lerp(mpos.y, y2_3 + cyC3, finP3);
                            mpos.z = lerp(mpos.z, z1_3 + czC3, finP3);
                            // 法线同步(绕Y后绕Z按finP3混合; mnorTrue下方整体继承)
                            float pnx1_3 = cY3 * mnor.x + sY3 * mnor.z;
                            float pnz1_3 = -sY3 * mnor.x + cY3 * mnor.z;
                            float pnx2_3 = cZ3 * pnx1_3 - sZ3 * mnor.y;
                            float pny2_3 = sZ3 * pnx1_3 + cZ3 * mnor.y;
                            mnor = normalize(lerp(mnor, float3(pnx2_3, pny2_3, pnz1_3),
                                                 finP3));
                        }
                    }
                    }   // pect gate end (built-in mesh only)
                }
                mnorTrue = mnor;
                // 转弯弯曲: roll=CS写入的体轴弧角(κ×体长, 钳±0.95), 头端不动
                // 尾端扫出弧线; 消费后清零(下方通用Rz不再叠加)
                float bendA = clamp(roll, -1.0, 1.0);
                roll = 0.0;
                if(abs(bendA) > 0.005){
                    float tBn = clamp((mpos.z - zLo) / zSp, 0.0, 1.0);
                    float thB = bendA * pow(max(tBn, 0.0), 1.35);
                    float cB = cos(thB), sB = sin(thB);
                    float dzB = mpos.z - zLo;
                    float xB0 = mpos.x;              // 弯曲前局部x(精确法线项用)
                    float nxB = cB * mpos.x + sB * dzB;
                    float nzB = -sB * mpos.x + cB * dzB;
                    mpos.x = nxB;
                    mpos.z = nzB + zLo;
                    // 圆弧弯曲精确法线: n' = Ry(thB)·n + thB'(z)·G, G=(−sB·x−cB·dz,
                    // 0, sB·x−cB·dz)(x,dz=弯曲前局部坐标) — ∂P/∂z切向含旋转角梯度
                    // thB'项, 纯Ry(thB)旋转漏掉它: 大弯曲(0.95)垂直屏幕时flank法线
                    // z偏差达±0.6主导剔除判定=误剔穿模
                    float dBdz = bendA * 1.35 * pow(max(tBn, 1e-4), 0.35) / zSp;
                    float gxB = -sB * xB0 - cB * dzB;
                    float gzB =  sB * xB0 - cB * dzB;
                    float nNx = cB * mnor.x + sB * mnor.z + dBdz * gxB;
                    float nNz = -sB * mnor.x + cB * mnor.z + dBdz * gzB;
                    float nNL = rsqrt(nNx*nNx + mnor.y*mnor.y + nNz*nNz);
                    mnor = float3(nNx*nNL, mnor.y*nNL, nNz*nNL);
                    float nTx = cB * mnorTrue.x + sB * mnorTrue.z + dBdz * gxB;
                    float nTz = -sB * mnorTrue.x + cB * mnorTrue.z + dBdz * gzB;
                    float nTL = rsqrt(nTx*nTx + mnorTrue.y*mnorTrue.y + nTz*nTz);
                    mnorTrue = float3(nTx*nTL, mnorTrue.y*nTL, nTz*nTL);
                }
            }
        }