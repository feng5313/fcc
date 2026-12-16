# 风吹吹（FCC） 风景，须有风！
# Fan See See (FCC) — A landscape needs wind!

在你珍藏的风景照片中加一些风，让鲜活的记忆重新呈现。

Add a touch of wind to your cherished landscape photos and bring those vivid
memories back to life.

风吹吹（FCC）将GPU渲染技术用于看图、修图。因此，如果您有一张高性能的显卡，可以充分利用。

Fan See See (FCC) applies GPU rendering technology to viewing and
editing photos. So if you have a high-performance graphics card, you can make
full use of it.

<p>
  <img src="./assets/Salzburg056.jpg" alt="演示照片 Salzburg056.jpg / Demo photo" width="250">
  <img src="./assets/Salzburg056_20-21-02_1.webp" alt="线框、天空UI示意图 / Wireframe & sky UI sketch" width="250">
</p>

🎬 演示视频（该照片在 FCC 内的显示效果）/ Video demo (the photo above as displayed in FCC):

<video controls muted src="https://github.com/user-attachments/assets/0b15dbb1-04a9-41de-a2be-6923975ad503"></video>

📖 使用说明 / User Instruction：**[中文](./docs/user-instruction.md)** · **[English](./docs/user-instruction-en.md)**

---

## 🛠️ 快速开始 / Quick Start

### 安装 / Install

1. 从 [Releases](https://github.com/feng5313/fcc/releases) 下载 `fcc-setup-<version>-x64.exe`。
   Download `fcc-setup-<version>-x64.exe` from [Releases](https://github.com/feng5313/fcc/releases).
2. 安装完成后双击任意图片即可体验。
   After installing, double-click any image to try it out.

### 从源码构建 / Build from Source

#### 前置条件（Windows）/ Prerequisites (Windows)

- **Visual Studio**（build.bat 默认调用 VS Community x64 `vcvarsall.bat x64`）+ C++ 工作负载
  **Visual Studio** (build.bat calls VS Community x64 `vcvarsall.bat x64` by default) + C++ workload
- **CMake ≥ 3.15**、**Git**、**Python3**
  **CMake ≥ 3.15**, **Git**, **Python3**
- DX11 后端需 DirectX SDK / Windows SDK 头文件
  The DX11 backend needs DirectX SDK / Windows SDK headers.

#### 一键构建安装脚本 / One-step build & install

```bat
install.bat
```

---

## ⚖️ 用户协议 / User Agreement

- **本软件源码开放，但并非免费**，完整条款见 [LICENSE](./LICENSE)（《用户协议》）。
  **The source code is open, but this software is NOT free.** Full terms: [LICENSE](./LICENSE).
- **风险自担**：本软件按「现状」提供，不附带任何明示或默示担保；使用者须自行承担运行本软件的一切风险与后果。不得使用软件内未提供的沟通方式打扰作者。
  **Use at your own risk**: provided "as is" without any express or implied warranty; users bear all risks and consequences of running this software. Do not contact the author through channels not provided within the software.

### 第三方组件许可 / Third-Party Licenses

- [THIRD_PARTY_LICENSES.md](./3rd/THIRD_PARTY_LICENSES.md)。


## ⚠️ 开发中，限时免费。 **
## **Under development — free for a limited time.**
