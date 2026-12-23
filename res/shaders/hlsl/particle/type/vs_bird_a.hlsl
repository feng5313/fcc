        if(type==5u){
            // === 飞鸟: 柔性扇翅 + per-species体型变形 ===
            // 鸟mesh UV分区: [0,1)翅内段 [1,2)翅外段 [2,3)尾 [3,4)头颈 [4,5)身体
            // 外翼相位滞后于内翼。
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
                    // 尊重面板扇翅频率参数(v8: 椋鸟默认3Hz由C++参数默认值提供)
                    flapHzB = emitters[emIdB].velParams.w;
                }
                }
            }
            float wingFreqB = max(flapHzB, 0.0) * 6.2831853;
            // vfxA=0: 滑翔展翅, 不强制扇 (特写/auto-test 用来验外形)
            bool glideB = (flapHzB < 0.02);
            if(!glideB){
                float phase = uTime * wingFreqB + phaseB;
                float stroke = phase + .15 * (1.0 - cos(phase));
                if(utag < 2.0){
                    float spanB = utag * .5;
                    float handB = smoothstep(.36,1.0,spanB);
                    float lag = stroke - .62*handB;
                    float ampB = bsv==2 ? .29 : bsv==1 || bsv==5 ? .69 : bsv==8 ? .43 : .54;
                    float angle = sign(mpos.x)*(.12 + ampB*cos(lag));
                    // 先调整弦向攻角，再绕纵轴拍动，左右翼镜像。
                    float st,ct,sa,ca;
                    sincos(-.16*sin(lag)*spanB,st,ct);
                    sincos(angle,sa,ca);
                    mpos.yz = ct*mpos.yz + st*float2(-mpos.z,mpos.y);
                    mnor.yz = ct*mnor.yz + st*float2(-mnor.z,mnor.y);
                    mpos.xy = ca*mpos.xy + sa*float2(-mpos.y,mpos.x);
                    mnor.xy = ca*mnor.xy + sa*float2(-mnor.y,mnor.x);
                } else if(utag < 3.0){
                    float st,ct;
                    sincos(.065*sin(stroke)*muv.y,st,ct);
                    mpos.yz = ct*mpos.yz + st*float2(-mpos.z,mpos.y);
                    mnor.yz = ct*mnor.yz + st*float2(-mnor.z,mnor.y);
                }
                mpos.y -= .013*cos(stroke);
            }
        }