// [cs_emit|switch] Fish 鱼群 (pt6) — 水平巡游, yaw状态机管理朝向(同鸟/昆虫); shapeParam=fsv
// 鱼体姿态pitch/roll由CS航迹+VS heading块处理, 禁随机翻滚
// 动态类型: shapeParam保留原始变体号0-255(注入表按变体号
// 索引物种参数; 内置鱼种表fsv钳0-9索引, 洄游判定=原始值9+非alias)
if(pt==6u){
    shapeParam = float(min(variant, 255u));    // 记录鱼种/编队索引供VS/FS/CS
    // 出生yaw按【类型锚角】同源公式 — atan(-vx,-vz)是锚0°(平视)公式,
    // 内置鱼群(type6非alias)锚90°(俯视,水平面=屏幕xy), 须用
    // atan(-vx,dir.y); 错向出生=全群同向斜冲边缘。
    // EMA槽(irv/ipv)同步初始化为出生yaw的sin/cos → yaw状态机首帧
    // yawTgt≡yawCur零瞬态(EMA(0,0)起步atan(0,0)=0是伪目标)。
    iyv = atan2(-dir.x, dir.y);
    irv = sin(iyv); ipv = cos(iyv);
    initPitch = 0.0;
    // 单鱼寿命长 (巡游持久); 群鱼略短保持循环流动性
    // 寿命钳[0.3,30]精确遵守设置(顶格30=无限1e5, 无限寿命规则在
    // 下方lifeExact外统一处理), 不做[25,60]大寿命钳制(观感无限)。
    life = clamp(life, 0.3, 30.0);
    initLife = life;
}
