# minlm.js v0.9.loop 独立候选版

以 v0.9 为基础。当前只验收文件操作、命令运行及其失败处理。暂不合并。历史数据按 agent-v09-loop、read-v09-loop、chat-v09-loop 隔离。工作目录中的真实文件不会隔离，请在临时目录测试。

所有构建和测试命令均从工程根目录运行。历史版本保存在 .archive/history-before-v0.9-loop.tar.gz，恢复时请解压到独立空目录。

## 运行 macOS arm64 版本

~~~bash
app="$PWD/bin/minlm-agent"
cd "$(mktemp -d)" || exit 1
"$app" ~/model-hub/MiniCPM5-1B --agent --context 8192 --max-tokens 1024 --temperature 0
~~~

编码模式下普通项目文件直接读写，write 能覆盖原文，不需要先 read。项目外文件、隐藏路径和 Shell 均直接执行，使用启动进程的用户权限。模型可修改项目外文件和访问网络。问答模式禁用工具。本轮只读禁用写入、编辑与命令。

## 基础行为

- list 列目录，read 读取文本，两者最多返回 1800 字节。长文件请用 edit 局部替换，避免用截断内容重写全文。
- write 新建或整体替换文本文件，父目录需要存在。edit 要求原文片段唯一。保留变更快照和撤销。手动另存为仍只新建。
- 写入文件、运行命令、写入后验证三种要求分别检查写入、命令成功退出、写入之后成功退出。没有相应结果时最多补一次。自动模式仍由模型自行选择动作。没有执行记录或写入后尚未运行时，最多额外核对两次，可能增加延迟。命令无固定超时，前台占用本轮，Esc 停止。进程存活不表示服务就绪。复测见 [验收用例](tests/ACCEPTANCE-v09.md)。
- 工具以函数说明和参数结构通过 stdio JSONL 交给推理引擎。只有解析后的工具调用能触发操作，普通文本和代码示例不会自动执行。

## 验证

从本目录运行。真实模型测试会直接执行模型生成的命令，临时目录无法隔离系统，请使用独立测试环境。测试脚本、验收手册和日志分别位于 tests/、tests/TESTING.md 和 tests/evidence/。

~~~bash
node tests/loop-test.mjs
node tests/context-test.mjs
node tests/xml-test.mjs
node tests/audit-test.mjs
node tests/changes-test.mjs bin/minlm-agent
node tests/io-test.mjs bin/minlm-agent ~/model-hub/MiniCPM5-1B
~~~

浏览器测试需要 Chrome 与 Playwright，可通过 PLAYWRIGHT_PATH 指定模块位置。

## 运行状态和语言

每轮发送后即时显示计时及推理、工具调用、结果核对等实际发生的阶段。点开用时查看步骤。运行中的秒数来自页面计时，刷新后读取本轮服务端记录。旧会话没有时间数据时不补造。计时表示已等待时长，不能证明服务已就绪。

默认英文，在侧栏底部设置中切换界面语言。切换会刷新页面，保留输入框草稿。偏好按浏览器来源保存，换端口后可能需要重选。运行中不可切换。模型输出、提示词、用户文本和工具原文不翻译。部分底层诊断仍以原语言显示。
