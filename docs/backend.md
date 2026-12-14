# backend — TA 后端（tavm）：最小 Lisp 内核编译器 + C 字节码解释器

（本文由原后端实验目录的 README 与 TODO 合并而成，随 Phase 1「结构归位」
落到 docs/backend.md；夹具与回归脚本在 test/backend/，编译器内核在
lib/bootstrap/，C 解释器在 src/vm.c（宿主装载/CLI 在 src/main.c）。）

- **值表示 = tinyactor NaN-boxing 原样**（tag 表、int48 sign-extend 全部照抄
  `ta.h` / `ta_inline.h`）。只有**编码**通用；内存所有权、GC 可见性、并发假设
  都**不**通用——那部分一律继承 TA，不在这里重做。
- **字节码/调用协议是新的**，只服务这个 VM 层。

## net 挂起原语的编程模型约束（惯用法）

`net.accept(fd)`（以及 read/write 的阻塞形态）挂起的是**整个 actor**：VM 把
proc 挂起等 fd 可读，不是挂起那一次调用。因此 accept 循环不能套在
`receive` 分支里——

```ta
// 反面教材（真实踩坑，ai6 W2-3，测试 120s 超时）：
receive {
  StopAccept -> 0
  _ -> match net.accept(fd) { ... }   // 永远到不了：外层 receive 先阻塞在邮箱上，
}                                      // 连接到达时没有 actor 在调 accept
```

连接到达时邮箱还是空的，receive 挂在邮箱上，`_ -> accept` 分支永远轮不到——
**没有人调 accept**，监听 socket 上的连接永远无人接走。Erlang/OTP 同构：
OTP 四十年也不提供 fd + mailbox 的 select，这里同样不做（要动 VM 最内层，
第二套挂起语义是负债）。

正确惯用法（范例锚点：`test/basic/net-unix.ta` 的 `retry_accept`）：

1. **accept 循环 = 裸递归**：`net.accept(fd)` 返回 `nil`（尚未就绪；VM 已挂起，
   不忙等）→ 继续递归；`-1`（listener 已关）→ 退出。
2. **优雅停止不发消息**：由 closer/owner actor 调 `net.close(fd)`，挂起的
   accept 被唤醒返回 -1 自然退出（`net.accept_after` 的 `'eof` 即「listener
   已关」语义）。
3. **accept 要同时响应控制面**：把控制面放**另一个 actor**（closer/owner），
   用 `monitor`/`'DOWN` 监督 acceptor 存活——不是把 accept 塞进 receive。
   多个 fd 的关闭请求由单 owner closer actor 串行化去重（防 double-close
   命中复用后的 fd）。

## 定位：VM 层的验证台，不是替代实现（2026-09 重定向）

**唯一目标：让 TA 的 VM 层变得更快。** 做法是给 TA 上层（tokenizer / parser /
typecheck）换一个**新的 VM 实现**，看能拿多少性能。lisp 内核就是那台新 VM。

```
TA 上层（全部保留,不动）
  tokenizer → parser → typecheck  ──►  ast（纯 sexp: symbol/pair/int/string）
                                              │
                                              ▼
                              ★ 对接协议 = 这个 sexp ★（kl 顶层翻转后升为 `Top`，见下）
                                    ↓                ↓
                        旧:codegen.ta → .tabc → src/vm.c   （自举链,不能碰）
                        新:lisp 编译器 → .tabc  → main.c+vm.c （唯一变的一层）
                                              │
                                              ▼
                        GC / 堆 / 调度 / C 模块 / arena  ← 全部继承 TA
```

**分层的硬边界**：

- **唯一变的是 VM 这一层。** tavm 不做 GC、不做调度、不做 C 模块、不做多单元
  链接——这些全是 TA 已有的能力，重写一份对不上。tavm 只负责「字节码 + 解释」。
- **对接协议是 sexp。** TA 的 `codegen.ta` 已经在吃一个纯 symbol/pair 的树
  （`head == 'lambda`、`sym == '+`），那就是既有接缝。lisp 编译器最终直接吃
  `driver.ta` 里 typecheck 之后的那个 `ast`，而不是自己 parse `.lisp` 文本。
  TA 侧那个 ast 同样可以改：`match` 之类的宏在**进 codegen 之前**就展开，
  让约定的 ast 词汇表更小、更容易对接。

  **现状（lower 直出 Top 后）**：接缝已从"裸 sexp"升为 `Top`（kl 的类型化 AST，
  `lib/bootstrap/ast.ta`）：`TA src --parse/typecheck/lower→ Top --compile→ 字节码`，
  `Top → .kl` 只是 I/O 序列化；`.kl → Top` 是它的逆，读入侧一处 `form.parse_program`
  （手写 `.kl` 与前奏文本）。形状判断（这是符号还是调用）只在那一处读入边界
  发生一次 —— 见 `docs/kl-format.md`。
- **不做「两个后端」。** 旧 `.tabc` 路径是自举输入（`ta.h` 的 `LOP_*` 枚举注释明写
  「新 opcode 必须追加在末尾、绝不能重编号」），碰它就断自举链。所以不存在「新后端接管、
  旧后端留着」——只有**同一个 TA 编译产物，由不同的 VM 解释**。
- **性能收益已量化**：collatz 1M 同一负载，tavm（桥接 TA 运行时后）≈ 6.3 s，
  tavm ≈ 8.7 s。纯自建内核时期曾测得 4.9 s，接回 TA 堆/GC 是有意的取舍。

## 管线

```
foo.lisp（TA sexp 字面量）→ compile.ta（纯函数编译器）→ foo.tabc（文本字节码）
                                                          → main.c 装载、vm.c 解释执行
```

- `compile.ta` — `Top` → 字节码。输入是 kl 的类型化 AST（`List(Top)`，见
  `lib/bootstrap/ast.ta`），输出 `[fns, consts, code]`。无副作用。**它就是当初
  规划用来替换 `codegen.ta` 的那一层**（codegen.ta 已随 #275 删除，compile.ta
  即现行编译层）。不再认 `.kl` 的**文本**词形：`match` / `!=` / `receive` 全在
  lower 期脱糖，本文件只剩 `Top` 变体的穷尽 match。
- `bytecode.ta` — **`.tabc` 落盘器**：`write_bc` 把 compile 的产物写成文本字节码，
  外加 `lib_src`（lisp 侧库文本，driver/bridge 编译前拼进单元头部）。
  原「读 `.lisp` 文本 → sexp.parse → compile → 写 `.tabc`」的文件驱动
  （`build()`/`main()`）已删（#286，见文件头注释）。
- `lower-ast.ta` — **对接层**：TA parser 的 ast（form 树）→ kl 的 `Top` 树，
  **直出 Top**（不落 form 出口：形状由 `ast.ta` 的类型钉住，故没有「降不了」
  的错误通道）。`match` / `!=` / `receive` / `null → nil` 都在这里脱糖终结。
- `form.ta` — **`Form`：原子 + 列表的通用树**（`FAtom(Const) | FList(List(Form))`），
  `.kl` 文本两侧与前端各层共用的那棵树。`form ⇄ Top` 的桥也在这里
  （`parse_program` / `encode_program`：`.kl` 词表的唯一形状入口）；`from_untyped`
  是未类型化老树进 `Form` 的动态入口，随前端迁移单调下降、最终删除。本文件只依赖
  `ast.ta`（原子直接复用 `Const`），没有环。
- `kl.ta` — **`.kl` 中间格式的 writer + reader**：`Form` 树 ⇄ 文本
  （`.ta → .kl → .tabc` 的中间层）。它是**序列化器不是 pass**：不脱糖、不排序、
  不动顶层顺序。driver 侧的接缝入口 = `--emit-kl <kl>` / `--from-kl <kl>`；格式 /
  引号规则 / 布局 / 门禁见 [kl-format.md](kl-format.md)。
- `main.c` + `vm.c` — 宿主与解释器（拆分前同为 `tavm.c`）：读 `.tabc`，跑，打印末表达式值。**当时形态是
  刻意剥到最小的**：单编译单元、无链接、无 cfunc、无 GC、无调度、无多 proc。
  留下的只有值表示 + 字节码 + 解释主循环。
- `match` 是纯编译期语法糖，展开成 `let` + 嵌套 `if` + `eq?`/`cons?`/`car`/
  `cdr`：无新 opcode、无新 `Ins` 变体、字节码格式不变。模式为字面量
  （int/true/false/nil）、`_`、变量绑定、`(a b)` pair 模式（可嵌套）。pair 模式
  是二元的，不支持 `(a b c)` 三元列表模式——与 TA 规范一致。
  **对接时这一层应该移到 codegen 之前**（TA 侧展开），让 ast 词汇表更小。

## 值表示（编码照抄 tinyactor）

```
TAG_INT    0xFFF1  (int48 sign-extend)
TAG_NIL    0xFFF2      TAG_TRUE 0xFFF3   TAG_FALSE 0xFFF4
TAG_SYM    0xFFF5  (48bit = 内部 id)
TAG_PAIR   0xFFF6  (48bit = arena cell 索引)
TAG_CLOS   0xFFF8  (48bit = arena cell 索引)
TAG_CLOS_ID 0xFFFB (48bit = fn_id，无自由变量免堆分配)
```

int 之外类型：高 16 位 tag，低 48 位负载。heap 对象 16B cell 对齐，
bump 分配，v1 无 GC。

## 一栈模型（显式 continuation，无 locals 数组、无返回栈）

帧 = 栈上一段连续 slot：

```
base+0          fn（closure 或 CLOS_ID）
base+1..n       args
base+n+1..+3    cont 三槽（TAG_INT）：ret_pc, caller_base, caller_cbase
base+n+4..      let/spill 槽（STORE 分配，sp 只增不减，RET 一次收回到 base）
```

调用协议（corta/cora 式 + 显式 continuation）：`(f a b)` →
`[code f][PUSH][code a][PUSH][code b][CALL 3]`。CALL n 原子完成：
flush acc（末参）→ 读 fn → 压 cont 三槽（ret_pc=pc+2, caller_base,
caller_cbase）→ reserve 整帧 → base 指向 fn 槽、pc=fn_entry。
RET k 沿指令操作数 k（= 本函数实参数，callee 元数编译期静态可知）
定位 cont：pc/base/cbase ← cont 三槽，sp 收回 caller 栈深。CALL/RET
严格对称：CALL 压 cont+jump（目标从闭包读），RET 弹 cont+jump
（目标从栈读）。cont 是栈上普通数据（TAG_INT 立即数，GC 惰性）。
TCALL = 帧内换人：旧 cont 原位交付新帧（base 不变），不增长。
entry/spawn 的帧 base=0、无 cont；RET at base==0 = 程序/进程结束。
槽号：locals 从 nargs+4 起编（槽 0 fn、1..n args、n+1..n+3 cont），
图像头 3 词 version nfns nconsts（TA_BC_VERSION，旧版本装载即拒）。

acc 是唯一的"寄存器"：每个表达式开始时 acc 已死（值不占栈），
值表达式结束时 acc=其值。纯编译期纪律，运行期零跟踪。

## 指令集（节选）

```
CONST u16      acc = consts[k]（常量池下标）
LOAD u16      acc = sp[base+i]          STORE u16   slot=acc（分配一槽，depth+1）
LOADF u16     acc = clo.free[i]         PUSH                    *sp++ = acc
ADD/SUB/MUL/DIV/MOD      l=pop; acc=l op acc   (int)
LT/LE/GT/GE/EQ           l=pop; acc=bool
PAIRP/SYMP     acc 原地变换（NOT/NULLP 已不在 ISA：`not`/`null?` 是库函数，
                见 compile.ta「null?/not 已移库（prelude.lisp，2.2）」注释）
CONS          l=pop; acc=pair(l,acc)    CAR/CDR    acc 原地取
TUPLE u16     实参约定同 CONS：n-1 个在栈上、末个在 acc（n=0 不碰栈），acc=tuple(按序)
TUPLE_REF     单字二元：元组在栈顶、下标在 acc，acc=tuple[i]（越界即隔离死亡）
TUPLE_LEN / TUPLEP        acc 原地取长度 / 判 tuple（与 pair 两种 heap kind）
JIF f         真→pc+2 下落进 then 假→cbase+f   JUMP u16   pc=cbase+u（fn 内相对偏移）
CALL u16      n = 参数数+1；压 cont 三槽后跳（见一栈模型）   TCALL u16  尾调用：帧内换人，旧 cont 交付新帧
RET k         弹 cont 恢复 caller（k = 本函数实参数，帧尾 cont 在 base+k+1..+3）；base==0 即结束
MAKE_CLOSURE u16 u16   fnid nfree；free 值 flush 前已按序 PUSH 在栈顶
GLOBAL u16    acc = CLOS_ID(fnid)（顶层 define 的引用）
```

上表是节选：现行执行 ISA 是 `ta.h` 的 `LOP_*` 枚举（`vm.c` 的 `dispatch[LOP_COUNT]`），
主干之外还有 `RESERVE`、`BUILTIN`（**actor 原语 spawn/send/recv/self 的现行分派路径**
——编译期固化整数 id、运行期 switch 派发，见 `ta.h`「actor 原语与调度」注释）、
融合指令 `LOADP/CONSTP/GLOBP` 与 `JIF_LT..JIF_EQ`。

## 性能要点

- **每函数 max_depth 编译期算好**（depthpass 模拟 d：PUSH/STORE +1，
  二元 -1，CALL/TCALL 净 d+1-n、瞬态 d+4 计入峰值（flush+cont 三槽），
  MAKE_CLOSURE d-nfree+1）。运行期唯一栈检查在 CALL/TCALL：
  `base + callee.maxd ≤ stack_top`，其余指令零检查。
- C 侧 computed-goto 分发，sp/acc 全程 C 局部变量。
- CALL 命中 CLOS_ID（GLOBAL 引用的顶层函数）直接取 fnid，零堆解引用。
- **明确后置的优化（防过早优化）**：常量融合 peephole（ADDC/EQC/DIV2
  →移位）、GC、reduction 抢占、prof。内核 v1 的价值在简洁与通用，
  先做对接层（sexp parser → 替换真实 ta），语义稳定后再谈优化。

## 语义定位（已定）

**lisp1，抄 Gleam**：顶层 define + 匿名 lambda，唯一值空间。`(f x)` 统一
调用——f 是变量/参数即调用其绑定的函数值（TAG_CLOS / TAG_CLOS_ID 走
同一条 CALL 路径）；顶层 define 引用走静态 fnid 表（GLOBAL）。无动态
作用域；lambda 词法捕获自由变量（LOADF，即 Erlang fun / Gleam fn 的
捕获）。无 lisp2 function cell。

## 编译器结构（四遍，各自简单）

1. **codegen** — compile_expr 产指令树；if 是复合指令
   `[OP_IF, c, t, f]`；lambda 递归出 fnrec，自由变量按首遇序编号，
   体内 LOADF / 父侧按序 LOAD(槽)/LOADF + MAKE_CLOSURE。
2. **flatten** — 复合指令展开、label 回填、常量入池（== 去重）。
3. **depthpass** — 模拟 d 得每函数 maxd。
4. 驱动写文件（entry 偏移 = 各函数头+码长前缀和）。

## 字节码文件格式（v2 文本，全空白分隔整数流）

```
<nfns> <nconsts>
<nameidx> <entry> <nargs> <maxd> <codelen> <code...>   × nfns
```

- `nameidx` = 定义名的常量池下标（-1 = 匿名：entry / lambda）；define 名由
  flatten 主动入池（文件内无调用的顶层 define 也要有名字，link_unit 按名解析）
- `entry` = 文件内绝对词下标；代码紧跟各自的 5 词头
- 常量节：`0 <val>`(int) | `1`(nil) | `2`(true) | `3`(false) |
  `4 <len> <bytes>`(symbol)，× nconsts

lisp symbol 编译期 = TA symbol（相等性即 ==）；常量池写名字
（`str.sym_to_str` 取名），C 侧按池序 intern。

**单编译单元**：一个 `.tabc` 就是全部。`link_unit()` 只做一件事——把 `GLOBAL`
操作数（常量池符号下标）按名解析成本文件的 `fn_id`；`CONST` / `MAKE_CLOSURE`
的操作数本就是本文件下标，无需平移。未定义的名字加载期报错 exit 1
（`tavm: unknown C function '<name>'`——`link_unit` 解析 GLOBAL 时经
`fatal_unknown_cfunc` 报出；重复定义才是 `duplicate global`），不等运行。
（同单元内 define/define_pub/const 撞名走得更早：typecheck pass 1 即报
`[E0006] duplicate global`（#289），到不了这里的加载期通道。）

**编译期未定义拦截**：未声明且未 define 的名字 = 编译错误（`undefined: g, nope`）
——名字错误在前端暴露，不留给运行期。

## 语言（内核 v1）

特殊形：`quote if begin lambda let define(顶层)`；值：nil true false 整数 symbol；
原生（烧平 opcode，最小自举集）：`+ - * / modulo = < <= > >= eq? cons car cdr
cons? symbol?`。无 `extern`——**跨单元链接与模块系统继承 TA，tavm 不重做**，
单编译单元内顶层 `define` 即全部符号。`null?` 这类可从 `eq?`/`if` 推导的一行函数
在用到的地方本地 `define`。
无 set——纯语言。`quote` 仅用于生成符号常量（'a => TAG_SYM）；quoted list
`'(a b c)` 不支持，链表用 `(cons ...)` 显式构造——对齐 TA 的 `[ ]` 哲学：
数据 reader 属于宿主，内核编译器不长出第二套数据字面量。

局限（v1）：只支持函数定义——`(define x (add 5))` 这类右值非 lambda 的
值定义不实现，用 `((add 5) 37)` 内联部分应用表达同样语义。

## 测试

原 .lisp 夹具端到端（8 正例 + 2 负例：`bytecode.ta` 的 `build()`/`main()`
编译 `test/backend/*.lisp`、`drv.ta` 驱动负例）已删——没有任何 runner/gate
消费这条路径，语义等价覆盖由对接层测试承担。

对接层的测试（TA ast 进、tavm 出）独立跑：

```sh
./test/backend/run_bridge.sh     # 38 正例实跑 + 1 负例编译期拒绝
# === bridge: 38 passed, 0 failed
# === negative: 1 rejected, 0 wrongly accepted
# === quiet: 1 passed, 0 failed
```

## cfunc：装载期解析一次，调用期走下标（Erlang 式，无声明）

tavm 自己没有函数库，宿主能力按名解析，不需要任何声明——但只解析一次：

**1. GLOBAL 在装载期定死。** `link_unit` 把「本单元 define 的名字」重定位成 fnid；
其余 GLOBAL 按名解析成 cfunc 下标（`vm_find_cfunc` → 带点名字 dlopen
`lib/<mod>.<ext>` 自动加载，照抄 `do_ccall` 的 miss 路径），操作数
存 `-(cf)-1`。CALL 期拿到负数直接 `vm->cfuncs[cf]` 调用：零按名查找、零
strcmp（同 Erlang call_ext：解析一次，热路径走下标）。解析不到则**装载时**
**显式报错**，退出 1，三种失败模式各有专项诊断（`main.c` 的
`find_cfunc_autoload`）：模块文件 dlopen 不到 →
`tavm: cannot load C module 'sexp' from <宿主旁>/lib/sexp.dylib: <dlerror>` + 构建提示
（路径按宿主可执行文件解析，唯一查找位置）；dylib 缺 `vm_load_self` 入口 → 报
「不是 TinyActor 模块 / ABI 不符」；入口跑了
但没提供被调函数 → 报「stale 构建或名字写错」。内建模块（str/net/…）成员名
写错则报 `tavm: unknown C function 'str.concat' (module 'str')`
（`fatal_unknown_cfunc`）。**不压 nil**——nil 在 TA 里
是「挂起/重试」的语义（issue #203 的结论）；cfunc 解析不到要么是库没装（dlopen
失败，路径 `lib/<mod>.<ext>`），要么是名字写错，两种都该当场现形而不是变成一个假值。

**2. 代价：调用头的名字错误从编译期挪到装载期。** 编译器不再维护 VM 原生表
副本（旧 `(extern ...)` 机制必然漂移，已删）。值位置的裸名仍走自由变量捕获、
entry 层编译期拦（bridge 的 `undef` 负例钉这一条）。

**3. native 值的 tag 是 `TAG_NATIVE`**，载荷 = `vm->cfuncs` 下标（link_unit
装载期解析，无平行表）。cfunc 调用前后必须 `proc_gc_enter/leave`——实参指针只在
GC 闸门关闭时有效（同 src/vm.c 的调用约定）。被调方的名字解析成 TA 的 cfunc
（`vm_new` 注册的那批：`str.*` / `list.*` / `print` …）。

`print` 就是 TA 的 `print`：打印值 + 换行、返回 nil。TA 没有 `println`，写了
按名 miss 直接报 `unknown C function 'println' (bare name: not registered by the
host VM)`，不再是拿到 nil 继续跑。`-q` 关掉「打印 entry 值」那一句。

## 库函数：prelude 只前置 `null?`

lisp 内核刻意不抄一份标准库（库/模块机制继承 TA），prelude 只提供 TA 真
builtin。`null?` 是 builtin，由 `bytecode.ta` 的 `lib_src()` 返回 **lisp 源码
文本**，驱动侧前置：文本管线（`main.build` / bridge）直接 `str.concat`
进源码；AST 管线（corpus1）`sexp.parse` 回 forms 再 `list.append`——旧
prelude.lisp 的教训仍然成立：lisp 数据是异构的，TA 的类型系统过不了，
文本拼接不碰类型层。

`not` 曾和 `null?` 一起前置，但这与 TA 分层相悖（当时 `not` 是 lib/bool.ta
的库函数，须 import）：用户 import `"tinyactor:lib/bool"`
之后与 prelude 的 `define not` 撞出 duplicate global（#235）。现 prelude 不含
`not`；且自 #586 起 `not` 已是核心 builtin（api.c cfunc + typecheck 承诺，
`!e` 糖免 import 可用），lisp 管线同样解析裸名 `not`。

## 性能基准

collatz 1M（1..999999 取 max steps => 525）：

| 实现 | 耗时 |
|---|---|
| `tavm`（`src/vm.c`，原版 TA VM） | ≈ 8.7 s |
| **`tavm`（桥接 TA 运行时，当前主路径）** | **≈ 6.3 s** |
| `tavm`（历史：剥到最小的自建内核，4.9 s） | ≈ 4.9 s |
| `vm_demo_acc.c`（含常量融合 peephole 的上限参照） | ≈ 2.9 s |

桥接后慢于自建内核期（4.9 → 6.3 s）：值的产生走 TA 堆 + moving GC，换来的是
与宿主完全一致的语义（bootstrap fixed-point 已实证）。栈安全纪律是编译期的：
bc 每个函数带 maxd（帧内峰值），CALL/TCALL 按 base+maxd 一次预留整帧，
NEXT 零检查 —— 栈检查只发生在 SP 变化的指令上。

## 对接层：lower-ast.ta（已完成，接缝已实证）

`lower-ast.ta` 就是「让 kl 编译器吃 TA 前端产物」的那一层：
`TA parser 的 ast`（form 树）→ `lower_program` → `Top`（`ast.ta` 的类型化 kl AST，
正是 `lisp compile.compile` 的入参类型）。
**37 个正例端到端跑通**（TA 源码 → 编译 → tavm 实跑 → 值相等）。

结论：**TA 的 form 树与 kl 词形差在词表，不在表示**（int / string / symbol /
nil / 扁平 cons 列表两边同形）。差的只有 3 处，全在 `lower-ast.ta` 里抹平：

| TA ast | lisp 需要 | 为什么 |
|---|---|---|
| `(define (f a b) body)` | `(define f (lambda (a b) body))` | 名字是 `car(sig)`，参数是 `cdr(sig)`；body 可能是多语句 → `begin` |
| `(let x init body...)` | `(let (x init) body)` | TA 无多绑定 `let`，恒右嵌套 |
| `import` / `type` / `const` / `type-sig` / `external_fn` | 丢弃 | 这些是 TA 编译期概念，lisp 内核不需要（模块系统继承 TA） |

外加 3 个 TA 侧词形 lisp 内核没有，各一条降级规则：
`and` / `or` → 临时槽 + `if`（短路且返回操作数本身，不是 bool）；
`list` → 嵌套 `cons`；`match` / `pipe` / `&&` / `||` / `[1,2,3]`
**TA parser 已经展开完了**，lower-ast 原样透传，一行代码都不用写。

> 这就是「把 match 之类的宏在 codegen 之前展开、让约定 ast 更小」的收益：
> 展开点选在 TA parser（已经在做），lisp 侧零成本。`match` 只需留在 lisp
> `compile.ta` 里做纯编译期脱糖（无新 opcode），或者干脆也上提到 parser。

运行：

```sh
./test/backend/run_bridge.sh
# === bridge: 38 passed, 0 failed
# === negative: 1 rejected, 0 wrongly accepted
# === quiet: 1 passed, 0 failed
```

正例覆盖 `define` / 多 define / 递归 / `let` 三种形态 / `begin` / 闭包 /
`quote` / `list` / `if-else` / `pipe` / `&&`/`||` / `import` 丢弃 / `match`，
外加 cfunc（`print` / `println` / 尾位置 native）、prelude（`null?` / `not`）、
以及入口约定（有 `define main` 自动追加 `(begin (main) nil)`；顶层特殊形式
`begin`/`if`/`let`/`quote` 走 `compile_form` 而非「当函数调用」）。
负例断言**不认识的东西必须在编译期被拒**（`undefined: g`、`undefined: spawn, g`），
而不是跑出错数——这是 lower-ast 不静默错降级的唯一保障。

## 语料覆盖：tavm 能跑多少真 TA 代码

`run_corpus.sh` 拿 `test/basic` 里 73 个非 `-errors` 文件逐个过一遍真实管线
（tokenize → parse → typecheck → lower-ast → compile → tavm 实跑），跟
`tinyactor run` 的 stdout 逐字节对拍（log 时间戳归一为 `[TS]`）：

| 指标 | 数量 / 74 |
|---|---|
| 编译通过（产出 `.tabc`） | **72**（97%） |
| └ 语义与 TA runtime **完全一致** | **70** |
| └ 编译过但输出不一致 | 2（`net-load` / `tls-lib`，负载/TLS 场景） |
| 编译器不收敛（挂） | 2（`http-lib` / `http-serve`） |
| 链接期拒绝 | 0 |
| parse / tokenize / lower 失败 | 0 |

剩余 4 个文件都在 net/TLS 家族，是 cfunc yield 重入与调度器在真实负载下
的深层问题（actor 集群 + 超时 + TLS 握手），不是语言/编译层缺陷：
`http-lib`、`http-serve` 挂（accept/handshake 等待链），`net-load` 丢消息
（collect 超时）、`tls-lib` 在 `tls.connect` 场景静默。另有一条已定位
未修的旁支：**未 import 的模块点调用会被编成同名 C cfunc**（如
`tls.connect` 直达 C `tls_connect` 而不是 lib/tls.ta 的 facade）——
expand_imports 只重写已 import 模块，属已知边界，见 git log
`28967c8` 之后的跟进项。

## 下一步

1. ~~`.tabc` 常量段加字符串 kind~~ **已做**：kind 5 = str len bytes，
   `const_words` / `parse_const` 两侧就位。
2. ~~补库 extern~~ **已做且更进一步**：extern 机制整个删除，宿主 cfunc 按名在
   装载期解析一次（Erlang 式），调用期走下标，编译器零副本。
3. `compile.ta` 的入口约定已定（有 `define main` 追加 `(begin (main) nil)`，包在
   `begin` 里而不是裸 `(main)`——裸调用落尾位置会编成 `ITCall(1)`，tavm 在
   最外层 entry frame 上会返回闭包本身而不调用它，表现为打印 `#<fn3>`）。
   下一步是把它接进 `driver.ta:1654` 那一行。
4. ~~tavm 的 arena 换成 TA 的 `proc_heap_alloc`~~ **已做**：求值栈就是 TA 的
   Proc 栈，闭包/字符串/pair 全走 `proc_heap_alloc` + TA 堆，GC 根 = `p->sp`
   区间精确覆盖；tavm 以 `make tavm` 链接 `src/*.o`（去 tavm.o）。
5. ~~`compile.ta` 加调用点 arity 检查~~ **已做，随后撤回**：arity 属 typecheck
   层，编译后端不重复查一遍。撤回后 `fn f(a, b)` 被 `f(1)` 调用（**少传**实参）
   编译通过、运行期由 VM `CALL_COMMON` 的 `fn_args` 检查
   `fatal("arity mismatch")` 响亮死亡（exit 1，不再"跑出别的值"）；
   **多传**实参本来就被 typecheck 拦（`[E0001] cannot unify`）。
   typecheck 侧对用户 define 的少传实参仍无检查 → issue #376。

## 多 worker 调度：运行所有权（owner）

协作式调度里「一个 proc 同一时刻只被一个 worker 跑」不自动成立。反例
（2026-11 实测，HTTP 服务 `NW=2` 必崩，`Assertion failed: p->gc_gate > 0`
/ 野指针写）：

`mbox_deliver` 把目标置 `PROC_RUNNING` 并入队之后，目标 proc 的 worker 还没从
`rt_ccall_at` 的 C 栈返回 —— `p->ccall` 挂着 arena、`RT_SLOT(p, at_slot)` 尚未
写回；poller 立刻判定 fd 就绪 → 又一条队列记录 → worker B 领走 → A 返回时
`RT_BLOCKED(p)` 因 state 已被改回 `RUNNING` 而为假 → A 继续写槽，而 B 已经
`proc_die` free 掉 `p->mem`。这类竞态的本质是「state 不区分挂起与预算让出」：
靠 state 反推返回原因的执行路径会把挂起误判成让出，再入队，直接双跑；
`do_ccall` 用显式 `return 1` 区分。

只把 `WAIT_IO → RUNNING` 的转换与入队包进 `wait_lock` **无效**：要防的是 A 那段
**C 栈还没收尾**，它不在任何锁里。所以引入 `Proc.owner`（三态原子，见 `ta.h`）：

| 值 | 含义 | 唤醒方怎么办 |
|---|---|---|
| `0` | 无人持有 | 直接 `runq_enqueue` |
| `1` | 某 worker 正在 `run_proc` | `CAS(1 → -1)`，把「还要再跑一次」记在 owner 自己身上 |
| `-1` | 正在跑，且期间被唤醒过 | 什么都不做，持有者收尾时会入队一次 |

持有者在 `run_proc` 返回后 `atomic_exchange(&p->owner, 0)`：拿到 `-1` 就入队。
握手全在一个原子上完成，没有「读一个字段再写另一个字段」的窗口 —— 那种写法
（先读 owner、再置 wake 标志）有一拍能丢掉唤醒，症状是 proc 永远睡着、请求挂到
客户端 5 分钟超时（实测到过一次：14s 的压测被一个挂死请求拖成 313s）。

出队处的 CAS 认领（`0 → 1`）兼作去重：队列里允许出现同一 pid 的冗余条目（唤醒
与持有者入队交叠），抢不到所有权就丢掉那一条，不会执行两次。

验证：`NW=2` `c=16` 6s × 5 轮（改动前每轮必崩）→ 0 崩、每轮 ~30 万请求；
`NW=8` × 4 轮同样 0 崩、0 错、0 挂；`make test` 328 PASS / 0 FAIL。
代价：每次预算让出多两次原子操作，`collatz1m` 仍是 3.98× tavm（改动前记录的
3.9× 同档，未被这次修复削弱）。

## 已知缺陷（独立分支/PR 修，不在主线）

- **`let` 槽与求值栈重叠**：`compile.ta` 的 `depthpass` 把 `IStore` 记作 `d+1`
  （即 STORE 应推进 sp），但 `vm.c` 的 `op_store` 只写 `stack[base+slot]`、
  **不推进 sp**。于是局部变量与求值栈共用 `base+1..`，后续 PUSH 会覆盖活着的
  局部。**精确触发条件**（2026-09 实测，四个形状对比）：

  | 形状 | 结果 |
  |---|---|
  | `(let (y (+ x 1)) (* y 2))` | 22 ✓ |
  | `(let (y (g x)) (+ y 1))` | 111 ✓ |
  | `(let (y x) (+ y (g 1)))` | 111 ✓ |
  | `(let (y x) (let (z (g y)) (+ y z)))` | **`arith on non-int`** |

    即：外层局部还活着时，内层 `let` 的**初始化式里带一次调用**。调用压栈时
  把外层局部盖掉。注意**不能**简单让 `op_store` 推进 `sp = base+slot+1`
  ——`CALL n` 的 `base = sp-n` 依赖 sp 与实参位置对齐，改了会破坏调用协议
  （fib/match/actor 全炸）。正解是修 `compile.ta` 的槽分配，让局部从求值栈
  之上起算。

  `lower-ast.ta` 的 `and`/`or` 降级不受影响（临时槽绑的是已求值的表达式，
  调用落在 `if` 分支）。

## 嵌回 TA：宿主面已打通（2026-09-30 实测；**本节方案已全部落地**）

> 状态：本节描述的改造已实现——`make tavm` 把 `main.c` 链到 `src/*.o`
> （去 `main.o`），值/堆/GC/符号表/打印/cfunc 全部走 TA 本体；extern、
> prelude.lisp、自造 print/println 已删。bridge 38 正例 + 负例 + quiet 全过。

目标不是"tavm 跑得比 TA 快"，是**能接回去**。接回去 = 除了 VM opcode 集
和 `compile.ta`，其余全部用 TA 的本体。据此，本文件此前描述的多处实现都是
分叉，且其中一处重犯了 `not` 的教训：

- `prelude.lisp` 把 `(define not ...)` 前置进**每个编译单元**。而当时的 `lib/bool.ta` `not`
  就是个普通 `pub fn`。这与 AGENTS.md 记的教训同类（当年 `not` 被 hack 成
  OP_NOT opcode 60 + typecheck builtin 承诺），性质更坏：不用 import、无法覆盖。
  （#586 后 `not` 正名为核心 builtin，`!e` 糖免 import 可用——那是明确决策，
  不是这条老路。）
- `print` / `println` 是 tavm 自造的，且**语义与 TA 相反**：TA 的 `print`
  换行（`src/api.c` 的 `cfunc_print`），tavm 的不换行。此前代码里"TA 的 print 不换行"
  的注释是错的。凡是比较过输出正确性的结论都要重测。

### 1. 宿主面不需要改 TA 一个字

`ta.h` 可独立编译；把 `main.c` 链到 `SRC` 除 `main.o` 外的全部对象上即可。
宿主序列照抄 `src/main.c` 的 `host_init()`（`vm_new()` + 那份 `vm_register_*_module`
注册表）。实测在同一次运行里完成：

```
val_string(p, "hello from TA heap", 18) → TAG_STRING，text 正确
vm_find_cfunc(vm, "str.concat")        → 5
vm->cfuncs[5].fn(vm, p, parts, 2)     → "ab"   （TA 堆上的真字符串）
vm_intern_symbol(vm, "my-symbol")      → 45
```

这正是独立 tavm 里 `str_concat` 会 segfault 的那条缝：宿主把 proc 显式传进
cfunc（签名里的 `p`）、堆是 TA 的，就通了。**TA 自己的 C 函数可以按名直接调用，
不需要任何适配代码**——tavm 的 `Native` 表与 TA 的 `vm->cfuncs` 同构。

### 2. tavm 的求值栈必须换成 TA 的 Proc 栈（已证明，非推测）

tavm 的求值栈是私有 C 数组 `Val *stack`。TA 的 GC 扫 `p->sp`，**看不见
C 数组**。实测：64 个只存在 C 数组里的 Val，跨一次会分配的 `str.concat`
之后 **6 个被回收/覆盖（58/64 存活）**；同样 64 个 `proc_push` 到 `p->sp`
的，**64/64 存活**。

这解释了 `vm.c` 里 `proc_gc_enter` 处的注释为何要对 C 回调关 GC 门：
C 模块会在自己的堆上分配，而 args 在 C 局部变量里。tavm 比那更糟——它是
整个解释器主循环，手里有几百个活 Val。**不能**对主循环套 `proc_gc_enter`
（那等于全程关门，即永不 GC）。

`ta.h` 无影子栈 / 根注册 API（已 grep 确认），所以没有更省的路：栈只能是
`p->sp`，用 `ta_inline.h` 里现成的 `proc_push`/`proc_pop`/`proc_peek`。

**推论**："tavm 不做 GC"不是"以后复用 TA 的 GC"，而是当前结构上**无法**用
TA 的 GC。现在没 GC 是撞对了。

### 3. 因此的执行顺序（被依赖关系强制）

1. 宿主接线（上面已证，不改 TA）
2. 求值栈 → Proc 栈（真正的活；之后 GC 才看得见 tavm 的活值）
3. payload/堆/符号表/打印器 → TA 本体。**payload 语义不同是硬阻塞**：
   TA 的 pair 负载是指针（`src/val.c` 的 `box_tag_payload(TAG_PAIR, (uint64_t)hp)`），
   tavm 是 arena 下标。TA 的 `car`/`cdr` 拿到 tavm 的 pair 会解下标当指针。
   13 处 `arena[val_payload(v)]` 机械替换为 `val_get_car`/`val_get_cdr`。
4. 删掉全部分叉：`prelude.lisp`、`TAG_NATIVE`/`g_natives`、`.tabc` extern 段、
   操作数里的负 native 下标、自造的 `print`/`println`、`bridge.linkneg`
   （TA 的语义是装载期按名解析一次 + dlopen 自动加载 + **解析不到就显式报错**，
   调用期直接走下标；不是静默给 nil）。

---

# tavm 主线 TODO

> 语义与现状见 README.md。顺序即优先级；每项完成后勾选并回填实测数字。

## ⚠️ 2026-09 重定向：Phase 4 的方向错了，已回退

**tavm 不是要替换 TA 的候选实现，是「换一套 VM 让 TA 变快」的验证台。**
真正的目标：给 TA 上层（tokenizer/parser/typecheck）换一个更快的 VM，拿到收益后
回灌 `src/vm.c`。唯一变的是 VM 这一层；**GC / 堆 / 调度 / C 模块 / 多单元链接
全部继承 TA，不重做**——重做一份对不上。分层与接缝详见 [design.md](design.md) §5「架构一览」。

Phase 4 的三个 Phase 里，**4.1（cfunc）和 4.3（actors）都是走偏了**：它们在
tavm 里重写了 TA 已有的能力（597+82 行），却对「四条 VM 优化」一条都没验证。
4.3 甚至选错了寄存器纪律（每步 `SAVE_REGS` 写回，而非 TA 的 C 局部 + 退出点
写回），为此付出三个 bug 的代价。**均已回退**，只留 4.2（match 纯编译期 desugar）。

保留的真正资产：collatz 1M **4.9 s vs tavm 8.6 s**，且剥到 669 行后仍是 4.9 s
——收益来自 VM 核心本身。

**下一步**：让 `compile.ta` 直接吃 TA `driver.ta` typecheck 之后的那个 `ast`
（对接协议），并把 `match` 之类宏移到 codegen 之前展开以压缩 ast 词汇表。

## 已落定（背景，不再动）

- [x] lisp 内核 v1：compile.ta + tavm.c，7/7 全绿（fib/closure/list/quote/collatz/collatz1m/map）
- [x] 语义锁定：lisp1 抄 Gleam——顶层 define 走静态 fnid 表（GLOBAL/CLOS_ID 零堆分配），
      匿名 lambda 走闭包值，`(f x)` 统一 CALL 路径；无递归匿名 fn（Gleam 也没有）
- [x] 基线（collatz 1M，同负载 max steps=525）：
      tavm 8.6s / **tavm 4.8s** / vm_demo_acc 2.9s（peephole 上限参照）
- [x] 支线：TA 主线 `symbol?` opcode **已合并**（#226，main @ 885b4e8）

## Phase 1 — 对接层（已完成：1.1 #227 / 1.2 + VM #228 / 1.3）

- [x] **1.1 `sexp.c` C 模块**（照 str/buf 模块接口）→ **已合并（#227）**
      `sexp.parse(text) → nil 结尾的顶层 forms 列表`（不是 `'end` 结尾——那是 TA 同构
      类型系统的 builder 脚手架，树异构后退休）；硬错误返回 -1，详情 `sexp.err()`
      （`__thread` 缓冲，worker 串行无竞态）。语法 v1：注释/quote 糖/int48/转义
      string/深度 10000。GC 门内安全已 TA_GC_STRESS=1 实证（27/27）；bootstrap.tabc
      byte-identical（C-only 证明）。落地后顺手删 compile.ta 的排除法 sym?。
- [x] **1.2 内部表示 ADT 化**（仅内部实现层）
      compile.ta 的**输入层保持 sexp 树**（pair/symbol/int，来自 sexp.parse）；
      内部实现层——指令树等中间表示——改 TA `pub type` ADT + match 解构，cons 链消失。
      **验证**：重写前后 7/7 `.tabc` byte-identical（同一组手拼 prog，旧编译器产物为基线）；
      tavm 7/7 输出一致（6765/85/15/hello/59542/525/(1 4 9)）。
      **期间发现并修复 VM bug**：深递归负载（编译器本身就是）下 actor arena 卡死——
      `proc_stack_reserve` 帧预留只在 heap 空 时允许 grow，heap 非空直接 fatal，
      而指令边界的 256B headroom 保证不了超深调用链。修复：预留被拒时走 `gc_collect`
      回退（与 `proc_stack_headroom` 同款纪律：OP_CALL 已 SP_PUBLISH、TA 栈即根集、
      gc_gate open），vm.c 侧 SP_PUBLISH 后重读被搬移的 closure_val。
      `make test` 221 PASS / 0 FAIL。
- [x] **1.3 测试文本化**
      main.ta 从手拼 builder 改为读 `.lisp` 文本；7 个测试程序迁移成真 `.lisp` 文件，
      端到端 `sexp.parse → compile.ta → .tabc → tavm` 保持 7/7 全绿。
      手搓 AST 出错整类问题（`'end` 泄漏那类）连根消失。
      **验证**：sexp 路径产物与 builder 路径 7/7 `.tabc` byte-identical（同一编译器对
      同构树）；tavm 7/7 输出一致；错误路径实测——parse 错误带行列号退出 1
      （`line 3, col 1: unbalanced '('`），缺文件报路径退出 1。`sa..sd` builder
      脚手架退役；compile.ta 零改动（`cons?` 收尾遍历天然兼容 nil 结尾）。

## Phase 2 — 模块化（v2 字节码）

> **注：2.2 的多单元链接 / extern / prelude 库单元已在重定向中回退**（模块系统继承
> TA）。下面保留为过程记录。留下的只有 2.1 的一半：单文件内 `GLOBAL` 按名解析
> （`link_unit()`）。两条「教训」仍然有效。

- [x] **2.1 链接器**：`.tabc` 的 GLOBAL 操作数 fnid → 符号名，loader 侧解析
      名字→fnid（.o 式链接，extern 函数 = 链接符号表补项）
      **验证**：7/7 输出一致（GLOBAL 符号重定位后 fib 递归自引用、map 匿名
      lambda 全走通）；重复 define 加载期 `duplicate global 'f'` exit 1；
      collatz1m 4.9s 无回归。
      实现：FnRec/FnW/FnBC 加 name 字段（define 名 / 0 匿名），IGlob 携带符号、
      flatten 入常量池（与 quote 条目去重共享），f 记录头 4→5 词；tavm
      `resolve_globals` 走 op 宽度表定位 GLOBAL 重定位，重复/未定义加载期 fatal。
      MAKE_CLOSURE 保持文件局部 fnid（链接时整体重定基，多文件在 2.2 落地）。
      **记录**：lambda 体内未定义名走自由变量捕获、entry 无闭包环境时运行期
      "LOADF on non-closure"——2.1 之前的既有行为，等 2.2 extern 落地时一并
      改成编译期诊断。
      **教训**：TA 宽松代码构造器 arity 不检查——FnRec 加字段漏改一处构造点，
      3 参模式遇 2 参值静默 miss 返回 nil，一路静默到顶层 match 才现形。
- [x] **2.2 库机制 + 编译期未定义拦截**：预编译 .tabc + 多文件链接；
      `null?/not` 从烧平 opcode 移到 lisp 层库（prelude.lisp → prelude.tabc，
      `null?`=eq? nil、`not`=if），opcode 只留最小自举集
      （算术/比较/eq?/cons/car/cdr/cons?/symbol?，OP_NOT/OP_NULLP 已删）。
      **编译期拦截**：未声明且未 define 的名字 = `Fail("undefined: g")` 编译错误
      （Out + Fail 变体；define 捕获链的 dfvs 并入 entry fvs 统一判）——
      2.1 遗留的"运行期 LOADF on non-closure"连根拔掉。
      **extern**：`(extern a b ...)` 顶层声明形（Bind(name,-2)，TA import 的
      对应物），compile_ref 的 `fid != -1` 统一走 GLOBAL 符号引用；
      tavm 多文件 unit 化（word/fn/const 三基址重定位 + 跨单元按名
      intern + link_units 名字注册/重定位），`tavm prog.tabc prelude.tabc`。
      **验证**：7/7 输出一致（6765/85/15/hello/59542/525/(1 4 9)），
      collatz1m 4.87s 无回归；负例 5/5——编译期 undefined: g / nope，
      链接期缺 prelude / 跨单元 duplicate 'dup' / extern 悬空 'ghost'。
      实现：flatten 主动把 define 名入池（纯库单元无调用点也有名字，否则
      nameidx 恒 -1、extern 永远链不到——2.1 的名字入池只靠调用点，
                  prelude 是第一个纯库单元才暴露）；bytecode.ta 编译 prelude（8 输出），
      Fail 时带名字列表退出 1；drv.ta + bad_*.lisp 负例固化为资产。
      **教训**：TA 变体名全局共享——`Err` 是 lib/result.ta 的 Result 构造器，
      lisp 这边 `Err(msg)` 静默构造了 Result.Err，typecheck 不报（compile()
      无返回注解，if 两臂类型 Result vs Out 不查）、match 静默 miss，
      一路 nil 到驱动才现形 → 改名 Fail 绕开（typecheck 缺陷，issue 已记）。

## Phase 3 — 优化（解冻部分）

- [x] ~~3.1 常量融合 peephole~~ —— **明确先不做**（已议定；早期实验数据留档备查）
- [x] ~~**3.2 GC**~~ —— **删除**：GC 继承 TA，tavm 不自搞一套
      （NaN-boxing 值表示本就照抄 ta.h；分配/回收接 TA 现有 GC）
- [x] ~~**3.3 reduction 抢占 / prof**~~ —— **删除**：reduction 抢占继承 TA 的
      `src/scheduler.c`；profiling 属 TA `src/vm.c` 侧，不在 tavm 验证

## 对接方式（~~方案 A：tavm 接管、旧 .tabc 路径删除~~ → 已否决）

**方案 A 作废**：tavm 慢慢长大接管一切、旧 tinyactor 冻结后删除。否决理由——
TA 复杂度下改不动编译器 + VM 架构，且「两个后端」不可行，必须只有一层。**不存在
「新后端接管、旧后端留着」。**

**现行方案（唯一变 VM 这一层）**：

```
TA 上层（保留不动）tokenizer → parser → typecheck → ast(sexp)
                                                  │
                                        ★ 对接协议 = 这个 sexp ★
                                    ↓                        ↓
                    旧:codegen.ta → .tabc → src/vm.c   （自举链,不能碰）
                    新:lisp 编译器 → .tabc  → main.c+vm.c （唯一变的一层）
                                                  ↓
                                GC / 堆 / 调度 / C 模块 / arena ← 全部继承 TA
```

- 旧 `.tabc` 路径是**自举输入**（`ta.h` 的 `LOP_*` 枚举注释明写「新 opcode 追加在末尾、绝不能
  重编号」），碰它就断自举链。所以目标形态是**同一个 TA 编译产物，由不同的 VM
  解释**，不是换一个编译器。
- 迁移路径：tavm 核心先剥到最小（已完成）→ `compile.ta` 改吃 TA 的 ast →
  `match` 之类宏移到 codegen 之前展开，压缩 ast 词汇表 → arena 换成 TA 的
  `proc_heap_alloc`（栈 + 累加器是 GC 全部根集合，见 `src/gc.c` 的根集注释），从而能进 `src/`。

## Phase 4 — tavm 长出运行时能力（~~4.1 / 4.3 整条作废~~）

**结论：这三项验证的是「tavm 能自造一套 TA 已有的能力」，不是「VM 更快」。**
唯一留下的 4.2（match 纯编译期 desugar）证明的是「不加 opcode 也能长出语言特性」，
方法论可留；4.1/4.3 连同它们那 679 行一并删除。回退后 `tavm.c` 1013 → 669 行，
**collatz 1M 仍 4.85-4.97 s**（基线 4.8 s）——收益本来就在核心里。

- [x] **4.2 match**：纯编译期 desugar——`lower-ast.match_desugar`（原在
      `compile_match`，kl-kernel 步 0 前移到 lower 期，`.kl` 里从此无 match 词形）
      把 match 展成
      `(let (t scrut) (if (test1 t) (arm1 t) ... nil))`，模式判定只用既有的
      `eq?`/`cons?`/`car`/`cdr`。**无新 opcode、无新 Ins 变体、字节码格式不变、
      tavm.c 零改动**（这是本项能便宜落地的关键）。
      模式：字面量（int/true/false/nil）、`_`、变量绑定、`(a b)` pair 模式
      （car 对 a、cdr 继续对 b，可嵌套）。pair 模式只解一个 pair，不支持
      `(a b c)` 三元列表——与 TA 规范一致（`cons(a,b)` 解一个 pair）。
      **验证**：`(20 14 99 nil 3)` 五种模式全对（字面量命中 / 变量兜底 /
      `_` / 无匹配→nil / 嵌套 pair）；原有 9 个正例无回归；负例 6/6；
      `make test` 0 failures。
      **顺带修掉一个 4.1 之前就存在的真 bug**：entry 的 `next_slot` 从 0 起，
      而槽 0 是帧的 fn 槽（`param_bindings` 从 1 编参数正是为此），于是顶层
      `let` 存进槽 0、覆盖调用已压栈的函数指针 → "call on non-function"。
      match 展开成 let，所以必踩；改 `Ctx([], 1, ...)` 即解。
      复现（与 match 无关）：`(lst (let (x 5) x) 9)`。
      **教训**：调试时先用**不含新特性**的最小用例复现——我一度以为是自己
      的 match 写错了，实际 `(lst (if 1 2 3) 9)` 之外的 let 用例同样炸，
      `git stash` 回 4.1 基线复现才定位到既有缺陷。
- [ ] ~~**4.3 actors**（597+82 行）~~ —— **已回退删除**：actor 调度、mailbox、
      抢占、per-proc 寄存器结构全是 TA `src/scheduler.c` 已有能力，重做对不上。
      它还选错了寄存器纪律（每步 `SAVE_REGS` 写回，而非 TA 的 C 局部 + 退出点写回），
      为此付出三个 bug 的代价。**回退掉的代码见 `git show 14942a1`**，三个 bug 的
      根因分析（让出点在 flush 之后 → acc 重复 push；entry 帧多预置槽 0 →
      覆盖 fn 指针；挂起 cfunc 重入 → 再 flush 一次）值得留给将来真正动
      `src/vm.c` 时参考。

## 支线（不占主线，记录在案）

- perf/vm-dispatch-demo 分支：stash@{0}（json.ta + vm.c wip）回该分支再 pop
- depth 从 AST 算（depthpass 双份逻辑）：等编译器变大后再动（已议，后置）