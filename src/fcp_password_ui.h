#pragma once
// ============================================================================
// fcp_password_ui.h — (#3038) 共享密码模态框(看图/编辑器共用单一实例)
//
// 用途: 打开加密.fcc输入主密码解锁 / 设定新密码(确认位) / 图层槽解锁与设定。
// Argon2id 派生(~0.2-0.5s)在 worker 线程执行, UI不阻塞; busy态显示进度文案。
// renderPwdDialog() 在 renderFrame 级无条件调用(renderer.cpp, extpay::renderDialog
// 同层) → 任意模式照常弹出。成功收割返回 true, 调用方据此重试载入/刷新。
// ============================================================================
#include <string>

namespace fcpui {

enum class PwdMode {
    Unlock,        // 输入既有密码解锁槽(单输入框)
    SetPassword,   // 设定新密码(输入+确认; slot<0=自动分配图层槽)
};

// 打开对话框(path=加密会话路径; titleKey=i18n中文原文; slot=目标槽)
void openPwdDialog(const std::string& path, const std::string& titleKey,
                   int slot, PwdMode mode);
// 关闭(若worker在跑则等其结束再清状态)
void closePwdDialog();
bool pwdDialogActive();

// renderFrame级每帧调用。返回 true = 本次收割了一次成功解锁/设定
// (okPending 消费; 调用方重试 showImage/编辑器载入/UI刷新)。
bool renderPwdDialog();

// (#3036) 一次性读取"用户取消了弹框(Esc/取消按钮)"标志 — renderer 据此
// 进入锁定档提示层(不重弹弹框防死循环, 点击提示层重开)。
bool pwdDialogJustCancelled();

}  // namespace fcpui
