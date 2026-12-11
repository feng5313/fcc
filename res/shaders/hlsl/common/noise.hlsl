// ============================================================================
// hlsl/common/noise.hlsl — 3D噪声公共库 (DX11译自 glsl/common/noise.glsl)
// 同源: cs_physics/vs_particle_mesh/fs_particle/fs_particle_mesh 四处复制统一。
// 数学等价性已逐字符验证(去空白对比 IDENTICAL) — 修改本文件将同时影响所有
// include 方的渲染结果, 变更需走视觉回归验收!
// 使用: #include "hlsl/common/noise.hlsl" (shader_manager 加载时文本展开)
// ============================================================================
// hash33: 3D哈希函数 — 将整数坐标映射到 [-1,1]³ 的伪随机梯度向量
// 用途: Perlin噪声的核心组件 — 每个整数网格角点需要一个确定性的伪随机
//       梯度方向, 用于后续的梯度投影插值
// 原理: 3组不同质数(127.1,311.7,74.7 / 269.5,183.3,246.1 / 113.5,271.9,124.6)
//        做点积将3D坐标投影到3个独立轴, sin+frac×大质数构造均匀分布的伪随机值
//        输出[-1,1]³方向向量, 作为该网格点的梯度方向
// 意图: 为Perlin噪声提供确定性随机梯度 — 同一坐标永远返回同一梯度(可复现)
// 合理性: 这是最经典的GPU Perlin噪声哈希方案, 性能好(无分支)且分布均匀
//         质数选择经过Perlin本人验证, 避免了周期性伪影
// ============================================================================
float3 hash33(float3 p){
    // 3组质数点积: 将(x,y,z)混合到3个独立标量 — 不同质数确保3个分量统计独立
    p=float3(dot(p,float3(127.1,311.7,74.7)),    // X: 第一组质数 → p.x的哈希分量
           dot(p,float3(269.5,183.3,246.1)),   // Y: 第二组质数 → p.y的哈希分量(与X独立)
           dot(p,float3(113.5,271.9,124.6)));  // Z: 第三组质数 → p.z的哈希分量(与X,Y独立)
    // sin×43758.5453123: 经典伪随机映射常量; frac取小数部分→[0,1]; ×2-1→[-1,1]
    return -1.0+2.0*frac(sin(p)*43758.5453123); // 输出: [-1,1]³ 范围的伪随机梯度向量
}
// ============================================================================
// perlin3D: 3D Perlin梯度噪声 — C1连续的平滑伪随机函数
// 原理: Perlin噪声(Improved Noise, 2002版)三步走:
//   1. 量化: i=floor(p)定位到8个整数网格角点, f=frac(p)是小数偏移[0,1)
//   2. 梯度投影: 每个角点用hash33获得伪随机梯度, dot(梯度, f-角点)得到该角点对当前点的贡献
//   3. 平滑插值: u=f²×(3-2f)是三次Hermite曲线, 保证在角点处导数=0(C1连续)
//      先沿X插值4条棱→再沿Y插值2个面→最后沿Z插值1个体
// 意图: 为法线贴图/流体游动提供空间连续的随机值 — 相邻像素采样连续过渡, 无网格纹
// 合理性: Perlin噪声是图形学标准方案(Oscar技术成就奖), C1连续性保证法线导数连续
// ============================================================================
float perlin3D(float3 p){
    float3 i=floor(p),f=frac(p);
    float3 u=f*f*(3.0-2.0*f);
    // 三轴嵌套lerp: 8角点梯度投影, 先X→Y→Z逐层插值. dot(hash33(角点),f-角点)=梯度投影
    return lerp(
        lerp(lerp(dot(hash33(i),f),                   dot(hash33(i+float3(1,0,0)),f-float3(1,0,0)),u.x),
             lerp(dot(hash33(i+float3(0,1,0)),f-float3(0,1,0)), dot(hash33(i+float3(1,1,0)),f-float3(1,1,0)),u.x),u.y),
        lerp(lerp(dot(hash33(i+float3(0,0,1)),f-float3(0,0,1)), dot(hash33(i+float3(1,0,1)),f-float3(1,0,1)),u.x),
             lerp(dot(hash33(i+float3(0,1,1)),f-float3(0,1,1)), dot(hash33(i+float3(1,1,1)),f-float3(1,1,1)),u.x),u.y),
        u.z);
}
// fbm3: 4-octave分形布朗运动 (cs_physics物理游动用; lacunarity=2 经典版)
float fbm3(float3 p){
    float v=0.0,a=0.5;
    for(int i=0;i<4;i++){v+=a*perlin3D(p);p*=2.0;a*=0.5;}
    return v;
}
// fbm3o3: 3-octave变体 (refine3 项16a: b3_forces 湍流降 octave 省 perlin, 第4层振幅0.0625视觉微弱)
float fbm3o3(float3 p){
    float v=0.0,a=0.5;
    for(int i=0;i<3;i++){v+=a*perlin3D(p);p*=2.0;a*=0.5;}
    return v;
}
// fbm3Rot: 旋转偏移变体 (fs_particle历史版: p*2.11+offset 去轴向伪影;
// 与fbm3数学不同 — 勿混用! fs_particle 渲染路径专用)
float fbm3Rot(float3 p){
    float v=0.0,a=0.5;
    for(int i=0;i<4;i++){v+=a*perlin3D(p);p=p*2.11+float3(1.7,9.2,2.3);a*=0.5;}
    return v;
}
