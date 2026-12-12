
    cbuffer CursorCB : register(b0) {
        float4 cursorPos;   // xy=屏幕坐标, z=1/screenW, w=1/screenH
        float4 cursorParam; // x=radius, y=shape, zw=pad
    };
    struct PS_IN { float4 pos : SV_POSITION; float2 local : TEXCOORD0; };

    // 哈希函数: 匹配CPU brushShapeStrength的颗粒随机
    float hash21(float x, float y) {
        uint h = (uint)(x * 127.1 + y * 311.7) * 2654435761u;
        h = (h ^ (h >> 16)) * 0x85ebca6b;
        return (float)(h & 0xFFFF) / 65535.0;
    }

    float4 main(PS_IN i) : SV_Target {
        float radius = cursorParam.x;
        int shape = (int)cursorParam.y;
        // 使用SV_POSITION的像素中心坐标做hash (MSAA下子样本值一致)
        float2 pxCenter = floor(i.pos.xy);
        float2 pxPos = i.local * radius; // 像素坐标(以光标中心为原点)
        float dist = length(pxPos);

        // shape 0: 圆形 — 空心1px线条
        // shape 1: 斜条 — 空心1px线条 (45度旋转矩形轮廓)
        if (shape == 0 || shape == 1) {
            float edgeDist; // 到轮廓线的像素距离
            if (shape == 0) {
                edgeDist = abs(dist - radius);
            } else {
                // 斜条: 45度旋转矩形
                float c45 = 0.7071, s45 = 0.7071;
                float lx = -pxPos.x * c45 + pxPos.y * s45;
                float ly = pxPos.x * s45 + pxPos.y * c45;
                float hw = radius, hh = radius * 0.35;
                // 到矩形边缘的距离
                float dx = abs(lx) - hw;
                float dy = abs(ly) - hh;
                // 外部: 到最近边的距离; 内部: 到最近边的距离
                if (dx > 0.0 && dy > 0.0) {
                    edgeDist = sqrt(dx*dx + dy*dy); // 角点外
                } else {
                    edgeDist = max(dx, dy); // 在边的内侧或外侧
                    edgeDist = abs(edgeDist);
                }
            }
            // 1px线条: 在轮廓0.5px范围内反色
            if (edgeDist > 0.5) discard;
            return float4(1.0, 1.0, 1.0, 1.0);
        }

        // shape 2: 喷枪 — 高斯密度 + 随机颗粒 (匹配CPU airbrush算法)
        if (shape == 2) {
            if (dist > radius) discard;
            // (#3381) 可见性保证: 颗粒随机discard在小半径下可能清空全部候选像素
            // (实测r=1约54%鼠标位置零像素), 违反"画布恒有可见光标"不变量(#2972)。
            // 强制绘制距中心≤0.75px内核: 任意位置最近像素中心距≤0.707<0.75,
            // radius≥1(drawInvertCursor门控)保证quad覆盖 → 恒≥1像素上屏;
            // 内核位于密度最高区, 大半径下仅1-4px实心核, 视觉影响可忽略。
            if (dist <= 0.75) return float4(1.0, 1.0, 1.0, 1.0);
            float sigma = radius * 0.4;
            float nd = dist / max(sigma, 0.001);
            float gauss = exp(-0.5 * nd * nd);
            // 使用默认hardness=0.8时的density系数
            float density = gauss * (0.15 + 0.55 * 0.8);
            // 颗粒随机 (使用像素中心坐标, MSAA下子样本一致)
            float rnd = hash21(pxCenter.x, pxCenter.y);
            if (rnd > density) discard;
            return float4(1.0, 1.0, 1.0, 1.0);
        }

        // shape 3: 粉笔 — 均匀颗粒 (匹配CPU chalk算法, 硬度x0.3使效果更柔和)
        // density = 0.26 + 0.74 * (hardness*0.3), hardness=0.8 → effective=0.24 → density≈0.438
        if (shape == 3) {
            if (dist > radius) discard;
            // (#3381) 可见性保证: 同shape2 — 颗粒随机discard小半径下可能清空
            // 全部候选像素(实测r=1约15%位置零像素), 强制距中心≤0.75px内核恒≥1像素上屏
            if (dist <= 0.75) return float4(1.0, 1.0, 1.0, 1.0);
            float density = 0.438; // 0.26 + 0.74 * 0.24
            float rnd = hash21(pxCenter.x, pxCenter.y);
            if (rnd > density) discard;
            return float4(1.0, 1.0, 1.0, 1.0);
        }

        discard;
        return float4(0,0,0,0);
    }
