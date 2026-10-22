        if(type==5u){
            // === 飞鸟: 柔性扇翅 + per-species体型变形 ===
            // 鸟mesh UV分区: [0,1)翅内段 [1,2)翅外段 [2,3)尾 [3,4)头颈 [4,5)身体
            // 单对大翅(mesh 6列细分): 扇动角沿utag从翅根→翅尖渐变(相位滞后)=柔性鞭动
            float utag = muv.x;
            int bsv = clamp((int)texIdxF - 52, 0, 9); // 鸟种 (TEX_FLY_BASE=52)
            float phaseB = frac(seed * 0.013) * 6.2832;
            // 扇翅频率: 随机用鸟种表; 锁定变体用面板 vfxA (0=滑翔)
            float flapHzB = (bsv==0||bsv==6) ? 8.0 : (bsv==1) ? 5.0 : (bsv==2) ? 1.5
                          : (bsv==3) ? 2.0 : (bsv==4) ? 2.0 : (bsv==5) ? 6.0
                          : (bsv==7) ? 3.0 : (bsv==8) ? 3.6 : 3.0;   // 椋鸟3Hz(#10931钦定)
            {
                int emIdB = (int)pdF(base+21);
                if(emIdB >= 0 && emIdB < uEmitterWindCount){
                    if(emitters[emIdB].extraParams.z > 0.5){
                        // 椋鸟7: 物种3Hz(面板鸟通用默认6Hz不适用#10931); 0=滑翔仍尊重
                        float hzPB = emitters[emIdB].velParams.w;
                        flapHzB = (bsv==7) ? ((hzPB < 0.02) ? 0.0 : 3.0) : hzPB;
                    }
                }
            }
            float wingFreqB = max(flapHzB, 0.0) * 6.2831853;
            // vfxA=0: 滑翔展翅, 不强制扇 (特写/auto-test 用来验外形)
            bool glideB = (flapHzB < 0.02);
            // 不对称拍翅: 下扇(power stroke)快而有力, 上扇(recovery)慢而柔
            float phRaw = uTime * wingFreqB + phaseB;
            float phMod = glMod(phRaw, 6.2831853);
            float flap01B;
            if(phMod < 3.14159) flap01B = phMod / 3.14159;              // 下扇: 线性(快)
            else flap01B = 1.0 - smoothstep(0.0, 1.0, (phMod - 3.14159) / 3.14159); // 上扇: 缓收
            // 体型在 generateBirdMesh(bsv): 禁止再统一缩放把10种捏成同一具香肠

            // === 柔性扇翅: 沿翅展角度渐变 (翅根→关节→翅尖) ===
            // 真实鸟类: 翅根先动, 翅尖滞后跟随 — 柔性鞭动, 非刚体旋转
            if(!glideB && utag < 2.0){
                // wingT: 0=翅根 1=翅尖 (utag∈[0,2)映射: 内段[0,1)→[0,0.5), 外段[1,2)→[0.5,1))
                float wingT = clamp(utag * 0.5, 0.0, 1.0);
                // per-species 扇角: 鹰小幅度慢拍, 雀高频小摆, 鹤优雅大慢拍
                float flapRangeB, flapMinB;
                if(bsv==2){ flapRangeB=0.55; flapMinB=-0.22; }       // 鹰: 小幅
                else if(bsv==4){ flapRangeB=1.10; flapMinB=-0.35; }  // 鹤: 大幅慢拍
                else if(bsv==1){ flapRangeB=1.30; flapMinB=-0.40; }  // 燕: 大幅快拍
                else if(bsv==3){ flapRangeB=0.85; flapMinB=-0.30; }  // 雁
                else if(bsv==7){ flapRangeB=0.95; flapMinB=-0.30; }  // 椋鸟: 小幅快拍(#2327)
                else if(bsv==8){ flapRangeB=0.90; flapMinB=-0.28; }  // 海鸥
                else { flapRangeB=1.00; flapMinB=-0.32; }            // 雀/鸽/火烈鸟
                // === 柔性: 相位滞后+幅度增益沿翅展分布 ===
                // 翅尖滞后0.10周期(~36°), 幅度×1.10(轻微甩动)
                float lagT = wingT * 0.10;                            // 相位滞后(周期比)
                float phLag = phRaw - lagT * 6.2831853;
                float phLagMod = glMod(phLag, 6.2831853);
                float flap01Lag;
                if(phLagMod < 3.14159) flap01Lag = phLagMod / 3.14159;
                else flap01Lag = 1.0 - smoothstep(0.0, 1.0, (phLagMod - 3.14159) / 3.14159);
                float ampGain = 1.0 + wingT * 0.10;                   // 翅尖幅度增益(轻)
                // 角度插值: 翅根角(滞后小)→翅尖角(滞后大+增益)
                float angRoot = flap01B * flapRangeB + flapMinB;
                float angTip  = flap01Lag * flapRangeB * ampGain + flapMinB;
                float angB = lerp(angRoot, angTip, wingT);
                // 前缘俯仰扭转: 轻微攻角变化
                float twistB = sin(phLag) * 0.10 * wingT;
                bool isLeftB = (mpos.x < 0.0);
                if(isLeftB){ angB = -angB; twistB = -twistB; }
                // 绕Z轴拍动(位置)
                float caB = cos(angB), saB = sin(angB);
                float pxB = mpos.x;
                mpos.x = caB * pxB - saB * mpos.y;
                mpos.y = saB * pxB + caB * mpos.y;
                // 绕X轴扭转(前缘攻角) — Y/Z分量旋转
                float ctB = cos(twistB), stB = sin(twistB);
                float pyT = mpos.y, pzT = mpos.z;
                mpos.y = ctB * pyT - stB * pzT;
                mpos.z = stB * pyT + ctB * pzT;
                float nxB = mnor.x, nyB = mnor.y;
                mnor.x = nxB * caB - nyB * saB;
                mnor.y = nxB * saB + nyB * caB;
                mnor = normalize(mnor);
            } else if(utag < 3.0){
                // 尾羽: 微微随扇翅俯仰 (反相小摆). 叉尾/扇尾已在mesh里, 禁止再拉Z
                if(!glideB){
                    float tailAng = sin(phRaw + 3.14159) * 0.06;
                    float caT = cos(tailAng), saT = sin(tailAng);
                    float pz = mpos.z, py = mpos.y;
                    mpos.z = caT * pz + saT * py;
                    mpos.y = -saT * pz + caT * py;
                }
            } else if(!glideB){
                // 身体/头: 扇翅反作用颠簸 (下扇时微升, 用flap01B峰值)
                mpos.y += flap01B * 0.05;
            }

            // 颈/躯干/头/喙/脚: 圆柱径向法线 (低模棱面黑纹根治) —
            // 细长颈每棱仅2面, 面积加权平滑后法线仍锐利, 特定光向下呈黑色
            // 锯齿棱线(麻雀对照实验证实: 短粗颈无纹/细长颈有纹=纯几何光照效应)。
            // 以脊柱z轴为轴把法线80%投影为径向+20%保留原法线, 光照连续圆柱化。
            if(utag >= 3.0){
                float2 radialB = float2(mpos.x, mpos.y + 0.095);
                float rlB = length(radialB);
                if(rlB > 1e-4){
                    mnor = normalize(float3(radialB.x / rlB, radialB.y / rlB, 0.0) * 0.8 + mnor * 0.2);
                }
            }
        }