// ============================================================================
// fs_paper_color.hlsl — @LUA_INJECT:fs_paper_color 注入体片段 (HLSL)
// 本文件非独立编译单元: 由lua读取+bake后整行替换宿主
// res/shaders/hlsl/particle/fs_particle_mesh.hlsl 中的标记行
// `// @LUA_INJECT:fs_paper_color` (对应GLSL版 inject/fs_paper_color.glsl)。
// 作用域(宿主mainBody局部): col(float3)/vType(uint)/vTexIdx(int)/vSeed/
// vNormalVS + rgb2hsv/hsv2rgb(common/pbr_core.hlsl)/fsLightDir()。
// 语法验证: temp/hlslC_inj_paper_color.hlsl harness (fxc ps_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 彩纸屑每片随机色相+金属光泽(未指定自定义颜色时) ===
// 随机色相: 红槽38/金39/蓝40; 彩虹41保持渐变; 报纸等其他变体不旋转
if(vType==3u && vTexIdx>=38 && vTexIdx<=40){
    float hpR = frac(vSeed * 0.0457) * 360.0;
    float3 hsvC = rgb2hsv(col);
    hsvC.x = frac(hsvC.x + hpR / 360.0);
    col = hsv2rgb(hsvC);
}
// ★金属光泽(风主#8506): 全彩纸屑变体38-41 — 铝箔/金属彩带质感。
// 方向高光(per-emitter光方向fsLightDir+视图空间法线) + 广域反光 +
// 掠射角闪光(翻滚时不同朝向闪烁=金属片特征)
if(vType==3u && vTexIdx>=38 && vTexIdx<=41){
    float3 Lm = fsLightDir();
    float3 Nm = normalize(vNormalVS);
    if(Nm.z < 0.0) Nm = -Nm;                          // 纸片双面
    float3 Hm = normalize(Lm + float3(0.0, 0.0, 1.0));    // V=(0,0,1)视图空间
    float specM  = pow(max(dot(Nm, Hm), 0.0), 28.0);  // 尖锐镜面高光
    float sheenM = pow(max(dot(Nm, Lm), 0.0), 3.0);   // 广域金属反光
    float glintM = pow(1.0 - abs(Nm.z), 6.0);         // 掠射角边缘闪光
    col += float3(1.0, 0.98, 0.92) * specM * 0.9;
    col += col * sheenM * 0.45;
    col += float3(1.0, 0.99, 0.95) * glintM * 0.35;
}
