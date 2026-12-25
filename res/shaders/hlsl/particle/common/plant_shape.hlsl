// 内置落叶、花瓣：按实际贴图槽取网格宽长比和长度倍率。扩展槽保留自身尺寸。
float2 plantShape(uint typeId, float texIdx, float typeBase) {
    float v = texIdx - typeBase;
    if (typeId > 1u || v < 0.0 || v >= (typeId == 0u ? 10.0 : 12.0))
        return float2(1.0, 1.0);
    return varParams[typeId * 1024u + uint(v) * 4u].yz;
}
