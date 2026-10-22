// 截屏录屏 GPU 合成顶点着色器 (#10886 GPU直通):
// SV_VertexID 全屏quad(无输入布局), uv 0..1 顶行v=0。
// 与 capture_compose_ps.hlsl 配套; 安装期 gen 暖机预编译(主线程运行期
// 编译被 #2228 闸拒绝, 须磁盘缓存命中)。
struct VS_OUT { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VS_OUT main(uint id : SV_VertexID) {
    float2 p = float2((id << 1) & 2, id & 2);
    VS_OUT o; o.pos = float4(p * 2.0 - 1.0, 0, 1); o.uv = p; return o;
}
