// cuda_device.h - 列举可用 CUDA 设备（NVML 动态加载，无 NVIDIA 驱动时为空）。
// 设置窗口下拉框数据源；选择结果写入 display.cuda_visible_devices（索引串，
// 如 "1" 或 "0,1"），启动时导出 CUDA_VISIBLE_DEVICES。
#pragma once

#include <string>
#include <vector>

namespace cudadev {

struct Info {
  int index;         // CUDA 序号（NVML 遍历序，与 CUDA 默认枚举一致）
  std::string name;  // 显示名（如 "GPU1 - NVIDIA GeForce RTX 2080 Ti (22528 MiB)"）
};

// 返回当前已枚举结果，**永不阻塞**：首次调用触发后台线程枚举（NVML init 可能
// 数百 ms），未完成前返回空表，之后某帧自动填充（设置界面每帧重绘可自愈）。
const std::vector<Info>& list();

}  // namespace cudadev
