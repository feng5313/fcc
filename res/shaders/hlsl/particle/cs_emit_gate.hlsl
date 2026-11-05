// ============================================================================
// [cs_emit_gate.hlsl] 发射CSMain公共头 (#2597 cs_emit拆分§3.1)
// = 原 cs_emit.hlsl L378-417 原样(全局ei→(em,li)线性映射/类型就绪检查/
// 每发射器配额/freeList头弹/#2540) + 宿主类型门(#2597新增)。
// ⚠ ei=全局发射序号(跨全部emitter的配额线性累) — rngState种子公式
//   (mid段: pi*2654435761+ei*40503+li*65521+uTimeSeed)消费它, 拆分后
//   各单元按"全局总组数dispatch+非本类型线程门内让出"保持bit级一致。
// ============================================================================
    uint ei=DTid.x; uint acc=0; int em=-1; uint li=0;
    for(uint i=0;i<uEmitterCount;i++){uint c=uint(emitters[i].emitParams.x);if(ei<acc+c){em=int(i);li=ei-acc;break;}acc+=c;}
    if(em<0)return;
    // 宿主类型门(#2597): 本单元只处理"行为域==EMIT_HOST"的emitter —
    // 行为域= uBehaviorAlias重映射后语义(与CPU侧emitQuotaByUnit分组
    // 同源同帧, 均消费s_cache.behaviorAlias上传表); 非本类型线程让出
    // (配额/freeList均未动, 零副作用)。gen单元=排除特化六类(其余全域
    // 含动态own-domain≥18/static18)。
    {
        uint tpG = min(uint(emitters[em].typeParams.x), 63u);
        uint alG = uBehaviorAlias[tpG >> 2][tpG & 3];
        uint bhG = (alG != tpG) ? alG : tpG;
#ifdef EMIT_U_GEN
        if (bhG == 4u || bhG == 5u || bhG == 6u || bhG == 8u ||
            bhG == 10u || bhG == 13u) return;
#else
        if (bhG != EMIT_HOST) return;
#endif
    }
    EmitterGPU e=emitters[em];
    // 类型未就绪禁止出生 — 动态注册类型(扩展register_type)在注册完成前,
    // sidecar/面板恢复的发射器照常emit: typeParams.y基址未定(texIdx落内置槽
    // =错槽错模"坏鱼")。从源头拒绝: uTypeVariantCount[type]=registry注册
    // 变体数(内置类型恒≥1; 动态类型register_type后=注册数, 未注册=0) —
    // =0即拒生(分配配额前return, 零计算零配额占用); 注册完成后CPU上传表
    // (uploadTypeUniforms TTL≤0.3s)下一帧自动开始出生。注册后mesh上传窗口
    // (~0.5s)出生的粒子texIdx正确/VS mesh空=顶点塌缩不可见(无视觉伤害,
    // mesh就位后自然显现=鱼群渐次出现观感)。
    int tveIdx = min(int(uint(e.typeParams.x)), 63);
    if(uTypeVariantCount[tveIdx >> 2][tveIdx & 3] <= 0) return;
    // === 每发射器配额 (先于freeList, 避免全局aliveLimit回退破坏空闲栈) ===
    // velParams.x = maxParticles; 无全局和时第一个发射器会占满配额导致后续"停止发射"
    uint emMax=uint(max(e.velParams.x,0.0));
    if(emMax>0u){
        uint prevAlive;
        InterlockedAdd(counters[0].emitterAlive[em],1u,prevAlive);
        if(prevAlive>=emMax){InterlockedAdd(counters[0].emitterAlive[em],0xFFFFFFFFu);return;}
    }
    uint pi=0xFFFFFFFFu;
    // 主粒子也限制在物理CS窗口内 (与fwAllocChild同一不变量: 活粒子索引恒<窗口)
    // #2540头弹: cursor从头取 — defrag升序入栈(低索引在前), 头弹=低索引优先
    // 复用 → 分配聚集低位 → maxLiveSlot随消亡自然回落 → 物理扫描窗口缩小
    uint spanE = max(uint(uPhysRange), 512u);
    for(int t=0;t<8;t++){
        uint pc;
        InterlockedAdd(counters[0].freeCursor, 1u, pc);
        if(pc >= counters[0].freeCount) break;
        uint cand=freeIndices[pc];
        if(cand<spanE && particles[cand].velLife.w<=0.0){ pi=cand; break; }
        // 陈旧活槽: 跳过(cursor已前进, 条目作废)
    }
    if(pi>=uMaxParticles){
        if(emMax>0u)InterlockedAdd(counters[0].emitterAlive[em],0xFFFFFFFFu);
        return;
    }
    InterlockedMax(counters[0].maxLiveSlot,pi); // 主粒子分配索引 (窗口回落安全下限)
