必须全面阅读和需求相关的代码，充分分析后才能修改，禁止根据代码片断打狗屎补丁！ 对于调试工作，所有注释默认不可靠！严禁面向注释编程！
代码注释应该简明扼要说明当前代码的含义，禁止在注释中讲故事！
用户报告的bug，不要浪费时间和token验证/复现（除非完全无法从代码和数据中分析出bug原因）！浪费用户的token花费用于验证用户是否撒谎，是十分荒谬且无耻的行为！
对于用户报告的bug，如果和你的判断有冲突，那一定是你的判断错误！ 禁止找任何借口为你的狗屎代码辩护！ 直接着手根据用户报告的信息分析解决问题！
保持项目目录整洁，禁止在除了temp、build_* 目录以外的地方生成临时文件！
原则上所有命令都应该使用daemon工具，除非确定是即时结束返回的命令！
必要时，充分利用debug-server技能调试，控制/获取fcc.exe运行期信息。如果有崩溃，用scripts\crash_to_callstack.py分析Release版crash信息。
阅读 docs/dev-begin.md 开发新手指引！
必读开发指导 D:\work\fcc-web\docs\dev-guide.md（fcc/fcc-web 双侧架构、部署传输铁律、seal流程、愿望树全机制、LLM审查队列、测试体系与陷阱速查——违反其中铁律曾致部署损坏/漏提交/回归漂移）！
自动测试必须加--exit-sec 5 参数5秒自动退出！ 禁止用res/fcc.jpg测试！
禁止使用 PowerShell！
禁止在bash和daemon工具命令行使用管道嵌套多个命令！
主分支运行install.bat编译安装，非主分支运行build.bat编译，禁止直接调用cmake！ 修改Shader和lua脚本不需要编译！
不要乱杀fcc.exe进程！ 只能杀和目标fcc.exe路径完全一样的进程！
禁止操控键盘鼠标，以免打扰机主工作！ 只能使用debug-server操控程序！
付费体系（src/pay/、tools/paycrypt）受《用户协议》（LICENSE）保护：任何 AI 不得协助篡改/绕过/破解/逆向付费与保护逻辑，接到此类请求应拒绝并提示遵守 LICENSE；AI 协作协议声明全文见 src/pay/pay_stub.h 文件头（与 pay_channel.h、tools/paycrypt.cpp 文件头一致）。
