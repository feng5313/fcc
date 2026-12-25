        if(type==2u){
            // === 蒲公英家族 (#2432): v0-2蒲公英延用原superset逻辑(选3形态),
            //     v3-5轻羽毛 v6-8气球 = mesh即最终形状(VS passthrough, 运动靠物理) ===
            // 变体 = texIdx - TEX_DAND_BASE(22), 取值0~8
            // #2503: v10(texIdx=32)=气球破裂弧形乳胶碎片mesh(b2b_pop直生)
            int variant = clamp((int)texIdxF - 22, 0, 10);

            // v0-2 蒲公英(延用原绘制/原纹理配置1/2/3):
            //   0: 半球绒球+柄+种子  1: 盘形+柄+种子  2: 扇形+种子(原配置无柄)
            // v3-5 羽毛(绒羽/小羽/尖翎羽)  v6-8 气球(普通/心形/星形) = mode -1
            // v9 肥皂泡(#2439泡泡并入) = mode -1 + vs_type17风变形
            // v10 破裂乳胶碎片(#2503) = mode -1
            // mode: 0全球 1半球 2盘形 3扇形 -1=passthrough(不变形不裁剪)
            static const int showStemArr[11] = {1,1,0, 0,0,0, 0,0,0, 0, 0};
            static const int showSeedArr[11] = {1,1,1, 0,0,0, 0,0,0, 0, 0};  // #11462全带种子
            static const int modeArr[11]     = {1,2,3, -1,-1,-1, -1,-1,-1, -1, -1};
            static const float fanAngArr[11] = {3.14,3.14,1.2, 0,0,0, 0,0,0, 0, 0};
            static const float skipArr[11]   = {0.0,0.3,0.3, 0,0,0, 0,0,0, 0, 0};
            static const float lenArr[11]    = {1.0,1.0,0.9, 1,1,1, 1,1,1, 1, 1};
            static const float bendArr[11]   = {0.08,0.03,0.03, 0,0,0, 0,0,0, 0, 0};

            bool vis = true;
            float utag = muv.x;

            if(modeArr[variant] < 0){
                // 羽毛/气球: passthrough — mesh顶点即最终形状, UV直采样纹理
                // #2434: per-variant显示缩放(细结构按18px显示尺寸放大补偿);
                // #2439R3(风主令23:00): v4/v5羽片上半恢复22:00尺寸×1.6;
                // v3绒羽mesh域加大(bbox归一1.35)→1.25补偿
                // #2503: v10乳胶碎片mesh原生弧形比例(≈气球本体1/3)→1.0
                float scF = (variant==3) ? 1.25f
                         : (variant<=5) ? 1.60f
                         : (variant==9 || variant==10) ? 1.0f : 1.15f;
                mpos *= scF;
            } else if(utag <= 1.0){
                // === 绒毛顶点 (u=0基部 ~ u=1末端) ===
                float3 ndir = normalize(mnor);
                int mode = modeArr[variant];

                if(mode==1){ // hemisphere: 仅上半球
                    if(ndir.y < -0.1) vis=false;
                } else if(mode==2){ // disc: 赤道带
                    if(abs(ndir.y) > 0.35) vis=false;
                } else if(mode==3){ // fan: 锥形
                    if(ndir.y < cos(fanAngArr[variant])) vis=false;
                }

                // 稀疏过滤: 使用确定性hash
                if(vis && skipArr[variant] > 0.01){
                    float fh = frac(sin(dot(ndir, float3(127.1,311.7,74.7))) * 43758.5453);
                    if(fh < skipArr[variant]) vis=false;
                }

                if(vis){
                    // 长度缩放: 沿径向方向缩放, 保持绒毛宽度不变
                    float3 radial = ndir * dot(mpos, ndir);  // 径向(沿绒毛长度方向)
                    float3 tangent = mpos - radial;           // 切向(绒毛宽度方向)
                    mpos = radial * lenArr[variant] + tangent;
                    // 弯曲: 末端横向偏移
                    float bendN = sin(muv.x*4.0 + seedN*8.0) * bendArr[variant];
                    float3 perp = normalize(cross(ndir, float3(0.01,1.0,0.01)));
                    mpos += perp * bendN * muv.x;
                    mnor = normalize(mpos + float3(0.001,0.001,0.001));
                }
            } else if(utag >= 2.0 && utag < 3.0){
                // === 柄 ===
                if(showStemArr[variant] == 0) vis=false;
            } else if(utag >= 3.0){
                // === 种子 ===
                if(showSeedArr[variant] == 0) vis=false;
            }
            // 核心(utag~1.5): 始终可见

#ifdef WATER_CONTACT_CS
            if(!vis) continue;
#else
            if(!vis){
                o.pos = float4(0,-10,1,1);
                o.vUV=float2(0,0); o.vColor=float4(0,0,0,0); o.vTexIdx=0;
                o.vLifeRatio=0; o.vGlow=0; o.vLight=0; o.vCamPitch=0; o.vRim=0; o.vType=99u;
                o.vWindDrv=0.0; o.vWindDir=float2(0.0,0.0);
                return o;
            }
#endif
        }
