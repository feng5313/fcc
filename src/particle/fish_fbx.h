#pragma once
// ============================================================================
// fish_fbx.h — 鱼群粒子真实FBX模型转换模块 (#1776)
//
// 需求: 用 D:\work\u2f\fish_out 海洋素材库的真实鱼类FBX模型替代粒子系统
//       鱼群的程序化模型(generateFishMesh), 利用素材的共享调色板贴图机制
//       (64×64 Color.png, 每鱼种一个色块, 各部件UV岛映射专属色块),
//       维持原 Pixel Shader 渲染效果(fs_particle_mesh.glsl 零改动)。
//
// 架构:
//   转换(启动一次, 带cache):
//     fbx::loadFbxScene(res/models/fish_fsv{v}_*.fbx) → bind世界顶点 →
//     朝向归一(素材头=+Z → 绕Y转180° 头=-Z) → 脊柱站点t(站点桶median求中轴/体半径) →
//     尾鳍分类(t>tTailRoot: 鱼类=径向超出尾柄/鳐=细鞭尾) →
//     UV标签编码(u=4+t身体 / u=chord尾鳍, v=截面角0背→1腹 — 与VS/FS约定一致) →
//     归一化(全长=fullLenF[fsv], y居中) → 三角形环绕序修正 → ParticleMesh
//   皮肤烘焙(atlas槽62+fsv):
//     仅体表三角按FS身体带映射坐标(t, 截面角×0.85)光栅化到256², 颜色=顶点
//     调色板UV最近邻采样(共享调色板机制); 鳍不烘焙 → 按FS设计继承体色
//     (#8315"鳍=身体皮肤延伸膜"); 空洞膨胀填充 → ptex::Texture
//   VS动画: 程序化尾摆行波不变(CS swimPhase/beatE物理联动), 仅根锚/翼增益
//     用转换实测常量(rootZTab/wingDenTab, 由convertConstants打印硬编码进VS)。
//
// 降级: res/models素材缺失/加载失败 → fallbackToProcedural()=true → 调用方
//       回退 generateFishMesh/generateFishSkinVariant(程序化鱼)。
// ============================================================================
#include "particle_mesh.h"
#include "procedural_textures.h"

namespace fishfbx {

// 素材fsv→res/models文件名 (选型: 形态+调色板配色+现实体量最相近替代)
// fsv0白条  fsv1锦鲤  fsv2鲑  fsv3鲨  fsv4鳐  fsv5海豚  fsv6鲸  fsv7小鱼群  fsv8大鱼群  fsv9海豚群
// (鲸缺→RightWhaleDolphin无背鳍鲸形替代; 锦鲤缺→WheelersShrimpGoby白+橙红替代)
int speciesCount();                          // =10
const char* speciesFile(int fsv);            // "fish_fsv3_greatwhiteshark.fbx"

// 加载(带cache幂等): 成功=true, 之后 getMesh/getSkin/常量 可用。
// exeDirUtf8: exe目录(res/与.cache/所在), 由调用方传入。
bool ensureLoaded(const char* exeDirUtf8);
void shutdown();

bool loaded();
// FBX转换失败时逐fsv回退: 该fsv mesh/skin有效=存在
bool hasMesh(int fsv);
bool hasSkin(int fsv);
const particles::ParticleMesh& getMesh(int fsv);
const ptex::Texture& getSkin(int fsv);

// 转换实测常量 (供VS硬编码对照; 仅fsv4翼增益非缺省)
float tailRootZ(int fsv);     // 尾鳍刚摆枢轴z(mesh单位, 头=-Z)
float wingGainDen(int fsv);   // 鳐翼摆增益分母(fsv4; 其余=0.25缺省)

} // namespace fishfbx
