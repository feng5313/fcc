# 风吹吹（FCC） 一个简单的看图工具，加了一点额外的功能。

开发目标：把你珍藏的图片库，变为真正的宝藏！

---

## ⚖️ 用户协议

**本软件源码开放，采用双轨授权。** 完整条款见 [LICENSE](./LICENSE)（《用户协议》），要点如下：

- **个人非商业使用免费**：自然人以个人、非商业目的使用本软件（含自行编译运行），免费且无期限限制。
- **商业使用须授权**：公司、组织等实体的使用，或以营利为目的 / 服务于经营活动的使用
  （商业展示、收费服务、生产或办公环境部署等），须事先取得版权人书面商业授权。
- **不得分发**：未经版权人事先书面许可，不得以任何形式分发本软件的源码或编译产物
  （源码托管平台正常的 fork / clone 除外）。
- **风险自担**：本软件按「现状」提供，不附带任何明示或默示担保；使用者须自行承担运行本软件的
  一切风险与后果。不得使用软件内未提供的沟通方式打扰作者。
- **自愿支持**：长期使用感到满意，欢迎自愿捐赠 / 赞助作者；不构成付款义务（详见 LICENSE 第七条）。

> 商业授权与捐赠方式以软件内或仓库公布的信息为准。第三方组件许可见
> [THIRD_PARTY_LICENSES.md](./3rd/THIRD_PARTY_LICENSES.md)。

---

## 🛠️ 快速开始

### 安装（最终用户）

1. 从 [Releases](https://github.com/baowuchen/fcc/releases) 下载 `fcc-setup-<version>-x64.exe`。
2. 安装完成后双击任意图片即可体验。

### 从源码构建（开发者）

#### 前置条件（Windows）
- **Visual Studio**（build.bat 默认调用 VS Community x64 `vcvarsall.bat x64`）+ C++ 工作负载
- **CMake ≥ 3.15**、**Git**（含 submodule）、**Python3**
- DX11 后端需 DirectX SDK / Windows SDK 头文件

#### 一键构建脚本
```bat
build.bat                :: Release（无 PDB）
build.bat Debug          :: Debug
build.bat install        :: Release + 打包独立安装器 EXE + 静默安装到 %LOCALAPPDATA%\fcc
```

---

## 📄 License

Copyright © 2024–2026 Feng — **风吹吹 (Fan See See, fcc)**

- **用户协议**：[LICENSE](./LICENSE) —— 源码开放、个人非商业免费、商业须授权、不得分发
- 第三方组件：[THIRD_PARTY_LICENSES.md](./3rd/THIRD_PARTY_LICENSES.md)
