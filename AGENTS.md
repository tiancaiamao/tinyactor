# AGENTS.md

## 可维护性原则

“设计编程语言不应该靠堆砌一个又一个的特性，而是应当移除那些让额外特性显得不可或缺的缺陷与限制。”

从第一性原理出发：不要只想着修眼前的 bug、加 feature 满足用户想法，而是找到根本性需求，最简化地实现。
不合理的需求应该砍掉——agent 要学会拒绝，理解需求之后完全可能给出更好的建议，而不是对人类言听计从。

代码可读性与功能模块化是维护这个项目最重要的点，**其它任何东西都可以为此让步**——功能、性能、哪怕是修 bug。
如果一个 bug 极难触发且危害有限，修它会引入特别高的复杂度，则可以不修，直到有更优雅的设计来简化问题。
但「不修」必须留痕：在 issue/PR 里写清触发条件与危害评估，供人类复核，不允许静默跳过。

### 熵减

**每加一行代码都要问：这份复杂度，五年后还有人愿意替我们付吗？**

- 每个 PR 都要能回答「净复杂度升还是降」。加代码的 PR 门槛更高：新机制必须比它替代的更简单，或补的是**真实**缺口。
- 首选减法：删代码、合并重复路径、两套机制收敛成一套（第二套实现就是负债，迟早漂移）。不拿「以后再说」的注释存技术债。
- 为「将来可能要用」提前写的抽象、参数、配置项，一律不加。
- 但不许为少写代码牺牲可读性：**可读性 > 性能 > 代码量**。
- 能靠**删掉一个限制**让问题整个消失，就不要靠加机制把它盖住。

代码是唯一事实来源（SSOT）。文档只写 high level 设计不写细节，代码足够简化到自解释。

## 吃自己的狗粮

写这个项目的人同时是这门语言的第一批用户。写代码时每一次「这里用起来别扭」都值得留痕到 `docs/ux-log.md`（本地产物，不入 git）：

- 记：多写/写错/查了半天的构造、指错地方的报错、绕过类型系统的地方、记不住的 API、文档没写的坑。**先记，不修**，维护者周期性 review。
- 不记：PR 描述能说清的实现细节、维护者自己的流程摩擦（CI 配置、本地要补跑的 gate）。
- 每条必须有**完备的独立上下文**，让无背景的人读完就明白问题。例：`list.nth` 越界静默返回 nil 而不是报错——期望行为、实际行为、影响，一句话写全。
- 解决（或有了「不做」的结论）后整条原文搬到 `docs/ux-log-archive.md`，末尾补 `→ 已解决：<PR/issue>`。活跃日志只留未解决项。

## 开发流程

- 禁止直接在 `main` 提交。所有改动走 feature branch + PR（squash merge）；本地 `main` 只用于 `git pull --ff-only` 跟踪 `origin/main`。
- 做新的改动之前，基于 origin/main 拉一个隔离的 git worktree 目录来工作。

## Focus & Triage

- 用户明确要求做 A 时，不要发散去做 B/C，一次只推进一个目标。
- 过程中遇到的改进点不要顺手修在主线上：单独开分支/PR 记录下来（一条分支一个问题，PR 描述写清背景），既不丢失也不打断主线。

## 分层原则

新功能 / bug fix 优先落在最外层，能不动下层就不动下层。
层级从外到内：**用户应用层 → 标准库层（lib/*.ta）→ 编译器层（lib/bootstrap/*.ta：tokenizer / parser / typecheck / lower-ast / compile / driver）→ VM 层（ta.h / src/*.c）**。
能在上层实现的，就不要动下层（编译期能报错就不加 opcode / VM 指令，lib/*.ta 能实现的就不碰编译器 builtin）。

## Build & Test

- Bootstrap: `make bootstrap`。fixed point 验证：连跑两次，`cmp` 产物必须 byte-identical。
- 测试：`make test`（必须 0 failures；比较耗时）。
- 提交 PR 之前必须 `make fmt`（格式化 C/C++；`.ta` 不在 clang-format 范围，靠手写风格 + bootstrap fixed point 保证一致性）。
- `lib/bootstrap.tabc`（自举种子）**入库**；修改 `.ta` 源码后必须 `make bootstrap` 重新生成并提交。同趟写出的 `lib/bootstrap/driver.kl` 是本地产物，不入 git。
- **合并冲突中 `lib/bootstrap.tabc` 不要手合**：解完源码冲突后 `make bootstrap` 重新生成（连跑两遍一致 = fixed point）再 `git add`。保留任何一边的旧产物会让 fixed-point gate 必然 mismatch。

## Compiler Tests

- `test/compiler/parser-ast.ta` — AST 文档测试，每种语法构造一一对应期望 AST；改 parser/tokenizer 语法时必须同步更新。
- `test/compiler/*-errors.ta` / `*-parse-errors.ta` 是负例（必须被编译器拒绝）。单独跑：`test/run_compiler_tests.sh`。
- 改 `lib/*.ta` 后必须 `make bootstrap` 再跑测试，否则测的是旧编译器。
- **改语言语法必须同步更新 `docs/ta-language-spec.md`**，并补测试：`test/basic/*.ta` 运行时正例、`parser-ast.ta` 正例、`*-errors.ta` 负例。只加语法忘维护文档/测试 = 不完整提交。

## 代码规范

TA 代码以 `docs/ta-language-spec.md` 为准，用最地道的表达来写（能跑 ≠ 地道）：

- 尽量写完整类型标注；`pub` 导出的标准库函数必须标注。
- 倾向 pattern match 而不是 if else。
- 单字符用 `'a'` 而不是 97；字符串连接用 `<>` 而不是 `str.concat`。

C 代码：

- 不要引入模块级全局变量（全局表、句柄池、缓存、mutex）——与 tinyactor 并发模型相悖。需要可变 C 资源（buffer / tls / process…）时，优先做成值（纯函数：输入状态、输出下一状态），其次单 owner actor + 消息。
- 有节制用宏：能用 `static inline` 函数就不写宏。