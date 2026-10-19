        if(type==2u){
            // === 蒲公英: 8+种形态, 根据texIdx变体变形 ===
            // 变体= texIdx - TEX_DAND_BASE(22), 取值0~9
            int variant = clamp((int)texIdxF - 22, 0, 9);

            // 变体配置:
            // 0: 球形中等绒毛+柄  1: 半球长绒毛+柄  2: 盘形稀疏长绒毛+柄
            // 3: 伞形稀疏+种子     4: 球形稀疏      5: 团状杂乱
            // 6: 密绒毛            7: 宽伞无种子    8: 中伞无种子  9: 窄伞无种子
            static const int showStemArr[10] = {1,1,1,0,0,0,0,0,0,0};
            static const int showSeedArr[10] = {0,0,0,1,0,0,0,0,0,0};
            static const int modeArr[10]     = {0,1,2,3,0,0,0,3,3,3};
            static const float fanAngArr[10] = {3.14,3.14,3.14,1.2,3.14,3.14,3.14,1.4,0.9,0.5};
            static const float skipArr[10]   = {0.0,0.0,0.3,0.3,0.4,0.0,0.0,0.3,0.3,0.3};
            static const float lenArr[10]    = {0.8,1.0,1.0,0.9,1.0,0.7,0.6,0.9,0.9,0.9};
            static const float bendArr[10]   = {0.05,0.08,0.03,0.03,0.04,0.2,0.08,0.04,0.03,0.03};

            bool vis = true;
            float utag = muv.x;

            if(utag <= 1.0){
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
                    // 分解mpos为径向分量和切向分量(宽度)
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

            if(!vis){
                o.pos = float4(0,-10,1,1);
                o.vUV=float2(0,0); o.vColor=float4(0,0,0,0); o.vTexIdx=0;
                o.vLifeRatio=0; o.vGlow=0; o.vLight=0; o.vCamPitch=0; o.vRim=0; o.vType=99u;
                o.vWindDrv=0.0; o.vWindDir=float2(0.0,0.0);
                return o;
            }
        }