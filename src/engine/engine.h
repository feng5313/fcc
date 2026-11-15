#pragma once
// ============================================================================
// engine/engine.h — 引擎核心伞头(外部统一 include 入口)
//
// L2 核心域: Object + Property(反射) + ClassDB(类注册)
// L3 场景域: Node 树 + WorldTree(单根场景图)
// 集成层  : engine_rpc(JSON RPC 通道, Lua/HTTP/host ABI v46 共用)
// ============================================================================
#include "object.h"
#include "class_db.h"
#include "node.h"
#include "world_tree.h"
#include "ui_context.h"
