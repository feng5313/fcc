// === #1822 lua注入: 彩纸屑每片随机色相+金属光泽(未指定自定义颜色时) ===
// 随机色相: 红槽38/金39/蓝40; 彩虹41保持渐变; 报纸等其他变体不旋转
if(vType==3u && vTexIdx>=38 && vTexIdx<=40){
    float hpR = fract(vSeed * 0.0457) * 360.0;
    vec3 hsvC = rgb2hsv(col);
    hsvC.x = fract(hsvC.x + hpR / 360.0);
    col = hsv2rgb(hsvC);
}
// ★金属光泽(风主#8506): 全彩纸屑变体38-41 — 铝箔/金属彩带质感。
// 方向高光(per-emitter光方向fsLightDir+视图空间法线) + 广域反光 +
// 掠射角闪光(翻滚时不同朝向闪烁=金属片特征)
if(vType==3u && vTexIdx>=38 && vTexIdx<=41){
    vec3 Lm = fsLightDir();
    vec3 Nm = normalize(vNormalVS);
    if(Nm.z < 0.0) Nm = -Nm;                          // 纸片双面
    vec3 Hm = normalize(Lm + vec3(0.0, 0.0, 1.0));    // V=(0,0,1)视图空间
    float specM  = pow(max(dot(Nm, Hm), 0.0), 28.0);  // 尖锐镜面高光
    float sheenM = pow(max(dot(Nm, Lm), 0.0), 3.0);   // 广域金属反光
    float glintM = pow(1.0 - abs(Nm.z), 6.0);         // 掠射角边缘闪光
    col += vec3(1.0, 0.98, 0.92) * specM * 0.9;
    col += col * sheenM * 0.45;
    col += vec3(1.0, 0.99, 0.95) * glintM * 0.35;
}
