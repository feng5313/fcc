# tests/viewer_geom — 帧几何映射单测 (#3117 优化15 试点域配套)

独立 `main`，不引 gtest，不接 CMake 主目标（与 tests/engine 同款模式）。
只测 `src/viewer_geom.h` 纯计算（图片像素→屏幕映射, T∘R∘S 与渲染管线同源），
零 ImGui/主程序依赖。

## 编译运行（MSVC 环境，仓库根目录执行）

```bat
mkdir build_pay_tests\viewer_geom 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT ^
   /Isrc tests\viewer_geom\viewer_geom_tests.cpp ^
   /Fe:build_pay_tests\viewer_geom\viewer_geom_tests.exe /Fo:build_pay_tests\viewer_geom\

build_pay_tests\viewer_geom\viewer_geom_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `viewer_geom tests: N passed, M failed`。

## 覆盖矩阵

| 组 | 内容 |
|----|------|
| 中心映射 | 图片中心→屏幕中心+offset（0/90/180/270 旋转下不变） |
| 无旋转角点 | 左上/右下角按 base*scale 对称展开 |
| 旋转90 | u,v 旋转公式（ru=u·c−v·s, rv=u·s+v·c）宽高互换语义 |
| 缩放线性 | scale=2 偏移翻倍 |
| 退化尺寸 | base<=0 → 该轴归一化取 0，落画布中心（无除零） |
| rotated90 | 90/270=true, 0/180=false |

## 试点域冒烟清单（cursor_cross → /world/ui/cross）

`build\Release\FanSeeSee.exe --debug-server --exit-sec 5` 后：
1. `POST /rpc/cursor/show {"line_w":3}` → ok:true，画面出现十字（前景层）；
   `POST /rpc/cursor/set {"x":100,"y":120}` → 移动到图片像素(100,120)。
2. `POST /rpc/node/find {"path":"/world/ui/cross"}` → 返回 id/className=CursorCross。
3. `POST /rpc/node/get {"path":"/world/ui/cross","key":"x"}` → value=100；
   `POST /rpc/node/set {"path":"/world/ui/cross","key":"visible","value":false}` → 十字消失（`cursor.get` visible=false）。
   （注: 节点基类为 engine::Node — UiNode 基已占用 x/y/w/h/visible 属性名且同名不覆盖，
   十字状态以自然名直连 St，避免反射遮蔽。）
4. `cursor show` 再开 → 十字恢复；图片隐藏/壁纸模式十字不显示（门控不变）。
