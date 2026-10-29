        if(type==16u){
            // === 昆虫翅膀扇动 — 大幅3D运动+强扭转+强身体颠簸 ===
            float utag = muv.x;
            int isv = clamp((int)texIdxF - 148, 0, 9);
            float phase = frac(seed * 0.013) * 6.2832;
            // wingFreq = 每秒振动次数(Hz), 乘2π转为角频率
            // per-emitter (emVfx.x) — 多昆虫发射器各自翅膀频率, 不再互串
            float wingFreq = max(emVfx.x, 0.01) * 6.2831853;
            // 非对称beat: 下扇猛烈(power stroke), 上扇优雅(recovery)
            float sinPhase = sin(uTime * wingFreq + phase);
            // 统一线性映射: sinPhase∈[-1,1] → flap01∈[0,1], 保证连续无停顿
            float flap01 = sinPhase * 0.5 + 0.5;
            // 身体颠簸: 仅蝶类(0-3,8,9)大幅颠簸, 其他物种不颠簸
            if(utag >= 2.25){
                float bobAmp;
                if(isv <= 3 || isv >= 8) bobAmp = 0.10;  // 蝶类/炫彩蝶/小精灵: 大幅颠簸
                else bobAmp = 0.0;  // 蜜蜂/甲虫/蜻蜓/豆娘: 不颠簸
                // 下扇时身体被推升 (用abs(sin)同步正向力)
                float beatForce = max(0.0, sin(uTime * wingFreq + phase));
                mpos.y += beatForce * bobAmp;
                mpos.y -= (1.0 - beatForce) * bobAmp * 0.3; // 上扇时微下沉
                // 横向摇摆 (蝶类特有 — 随beat左右晃)
                if(isv <= 3 || isv >= 8)
                    mpos.x += sin(uTime * wingFreq * 0.5 + phase + 1.5) * bobAmp * 0.5;
            }
            if(utag < 2.25){
                bool isHind = (utag >= 1.0);
                bool isLeft = (mpos.x < 0.0);
                // 扇翅角度范围 — 从水平下方到竖直上方
                // flap01=0 → 翅膀略低于水平(下扇终点), flap01=1 → 翅膀竖直(上扇终点)
                // 映射: ang = flap01 * range + minAng
                float flapRange, flapMin;
                if(isv == 5){
                    // 甲虫: 前翅(鞘翅)完全不振动(ang=0); 后翅(翅膜)以展平为基准小幅振动
                    if(!isHind){
                        flapRange = 0.0f; flapMin = 0.0f;  // 鞘翅: 静止覆盖背部
                    } else {
                        flapRange = 0.70f; flapMin = -0.20f;  // 翅膜: 展平基准±20°
                    }
                } else if(isv == 4){
                    flapRange = 0.50f; flapMin = -0.24f;  // 蜜蜂: 展平状态振动 (~-14°~+14°)
                } else if(isv == 6){
                    // 蜻蜓: 展平基准振动, 振幅中等(前后翅反相)
                    flapRange = 1.00f; flapMin = -0.30f;  // 展平±30°
                } else if(isv == 7){
                    // 豆娘: 展平基准振动, 振幅较小
                    flapRange = 0.70f; flapMin = -0.20f;  // 展平±20°
                } else if(isv == 8){
                    // 炫彩蝶: 飞行大幅扇翅 (展示模式统一在下方全物种处理)
                    flapRange = 3.0f; flapMin = -0.50f;
                } else {
                    flapRange = 3.0f; flapMin = -0.50f;  // 蝶类: 大幅扇翅 (振幅加倍)
                }
                // 蜻蜓/豆娘后翅: 与前翅反相振动(更真实的飞行姿态)
                if((isv == 6 || isv == 7) && isHind){
                    flap01 = sin(sinPhase + 3.14159) * 0.5 + 0.5;
                }
                // 展示模式(#2482 单粒子导出pose=display): 全昆虫物种统一
                // 翅膀固定近水平展开(标本式翅面图) — 幅度钳制+相位定标,
                // 覆盖各物种/变体(含炫彩蝶全部variant), 非单物种分支
                if(uInsectDisplayMode > 0.5){
                    flapRange = min(flapRange, 0.34f);
                    flapMin = max(flapMin, -0.07f);
                    flap01 = 0.28f;
                }
                // 映射flap01到角度: 水平下方→竖直上方
                // 原理: flap01∈[0,1]线性映射到[flapMin, flapMin+flapRange]弧度范围
                float ang = flap01 * flapRange + flapMin;
                if(isHind && isv != 6 && isv != 7) ang *= 0.82; // 后翅幅度为前翅82%(空气动力学耦合)
                if(isLeft) ang = -ang;                           // 左翅反向(对称扇动)
                // === 3D翅膀运动: 绕Z轴旋转(身体纵轴) + 沿翅长轴扭转 ===
                // 需求来源: 翅膀扇动动画 — 翅尖上下运动+扭转
                // 数据来源: ang(扇动角度), mpos(Mesh空间顶点, 已Y↔Z交换), muv(UV)
                // 原理: 新坐标系 — X=翅长(左右), Y=翅法线(上下), Z=身体纵轴(前后)
                //       翅膀在XZ平面展开, 法线=(0,1,0)
                //       绕Z轴(身体轴)旋转ang: X→Y方向位移, 翅尖(x最大)Y方向位移最大 → 上下扇动
                // 正确性: 绕Z轴旋转矩阵 RZ(ang)作用于:
                //         x'=cos*x-sin*y, y'=sin*x+cos*y (z不变)
                //         翅膀初始y=0 → x'=cos*x, y'=sin*x (y'>0=翅尖抬起, <0=下压)
                float wingU_val = frac(utag);
                float wingDist = wingU_val;  // 0=翅根, 1=翅尖
                float ca = cos(ang), sa = sin(ang);
                float px = mpos.x;
                // 基础旋转: 绕Z轴 — X→Y (翅膀上下拍动)
                mpos.x = ca * px - sa * mpos.y;  // x' = cos*x - sin*y (y初始=0 → cos*x)
                mpos.y = sa * px + ca * mpos.y;  // y' = sin*x + cos*y → 翅尖(x大)上下扇动
                // mpos.z不变(翅宽方向=身体前后, 不参与扇动)
                // 翅膀平坦: 无扭转(twist) — 扭转会造成翅尖弯曲
                // 法线同步旋转 — 绕Z轴(与位置相同的旋转矩阵)
                // 数据来源: mnor(Mesh空间法线, 翅膀初始=(0,1,0))
                // 原理: 绕Z轴旋转: N'=(Nx*cos-Ny*sin, Nx*sin+Ny*cos, Nz)
                // 正确性: 初始法线(0,1,0) → (-sin(ang), cos(ang), 0)
                //         法线随扇动从正Y(背部朝天)倾斜 → 光照随扇动变化 ✓
                float norX_old = mnor.x, norY_old = mnor.y;
                mnor.x = norX_old * ca - norY_old * sa;
                mnor.y = norX_old * sa + norY_old * ca;
                mnor = normalize(mnor);
                // Z-sort纯靠mesh顶点顺序(后翅先画,前翅后画), VS不做z偏移
            }
        }