# 设计决策记录（PR #15 review 对齐）

> 与用户在 PR #15 review comments 对齐过程中确认的设计决策。
> 每个决策：结论 + 理由 + 影响面。实现前以此为准。

## D1. 外部 C 模块类型声明机制（external fn）

**结论**：独立声明文件 `lib/<mod>.ta`（与 dylib 同名），语法 `external fn` + 可选绑定。

```ta
// lib/mymod.ta —— mymod.dylib 的声明文件（外部模块作者只写这个 + .c）
external fn double(x: Int) -> Int = "mymod" "double"   // 显式绑定（C 侧名不同时）
external fn greet(name: String) -> String              // 缺省 = 模块名.函数名同名
```

- **装载即生效，import 才有类型承诺**：`.tabc` 装载时 `link_unit` 对**已注册**的模块按名解析并自动 dlopen；编译期要调用某个 C 模块，必须 `import` 它的 `external fn` 声明文件——`import` 才把签名注册进 typecheck 环境。不 import 就调用是硬错误 `[E0004] module '<mod>' has no export '<fn>'`（宽容 dotted-call 路径只覆盖编译期已在 env 里的模块：`vm`/`int`/`float`/`net`/`timer`/`cov` 与硬编码的 `str.*`，见 `docs/c-module.md` §1）
- 类型语法**无需扩展**：现有标注语法已覆盖 Int/String/Bool/Nil/Pid/Pair/泛型（'a）/箭头（a -> b）/复合（List(Int)）；`pair` 经 `t_base` 自动得到 t_pair()
- **内置静态模块（str/net/file/vm）留在 typecheck extend 链**：它们是 main.c 静态注册，非 dylib，声明文件机制不适用（用户：标准库在 typecheck 写问题不大）
- **迁移验证案例（一步到位）**：`demo`（建 lib/demo.ta + 测试加 import demo，成为完整模板）+ `http`（建 lib/http.ta + 删 typecheck.ta e60-e62 的 http 行；kv_server/http_server 已 import，回归验证）
- check-modules.sh 的职责被声明文件机制替代 → 用户明确「不需要这种东西」（去留见 D6）

## D2. 布尔逻辑对齐 Gleam

**结论**：外部语法 `&&`/`||` 中缀，AST 保持 `('and a b)` / `('or a b)`。

- TA 源码写 `a && b` / `a || b`；`&&` 优先级高于 `||`（gleam 一致：`a && b || c` = `(a && b) || c`）
- parser 转换：`&&`/`||` → `('and x y)` / `('or x y)`；**codegen 的 compile_and/compile_or 与短路逻辑不动**（7de77f4 保留）
- **砍掉外部 `and`/`or`**（中缀 + `(and ...)` 前缀形式），恢复为普通标识符
- **语义严格 Bool**：操作数 + if 条件 typecheck 必须 unify 到 Bool，非 Bool 编译期报错；and/or 返回 Bool（不再是值返回，0 不是 truthy）
- 配套：logic-and-or.ta 重写为 Bool 语义；新增 if 严格检查 + `&&`/`||` 负测试；tokenizer 支持 `&&`/`||` token
- 影响面已审计：lib/*.ta 内部零 and/or 使用、if 条件全部是 Bool 表达式 → 收紧零破坏

## D3. 模块级编译（B 方案：编译期链接）

**结论**：模块预编译为 `.tabc` 段 + `.sig` 签名表，主程序 import 时**编译期拼接（链接）**进输出，仍是单文件 .tabc。

- 产物放 `lib/<mod>.tabc`（与源码同目录，仿 dylib 约定）；签名走 `modsig.ta` 管的 sig cache（`.build/modules/<name>-<key>.sig`），仓内无入库的 `lib/<mod>.sig`
- **tavm/运行命令零改动**：多单元链接在编译器侧完成（driver/`.kl` 链接），输出仍单文件；早先设想的 VM 侧 `vm_append_module` **已无定义**（仅 `src/api.c` 里 `vm_intern_symbol` 上方注释还提到这个名字）
- **非 pub 不导出**：签名表只含 pub 函数（pub 是真正的接口边界）；非 pub 编译期不可见（主程序 typecheck 拦截）
- **命名空间隔离推迟**：符号冲突现阶段未爆发，不做模块前缀系统（光谱原则，不过度设计）
- **附带收益**：`math.abs` 等 TA 模块 dotted 调用从 permissive（find_fn 拆前缀 + fresh var）变成**有类型承诺**（跨模块 typecheck 生效）
- freshness：源码 mtime vs 产物 mtime，过期重编译模块
- 与 D1 衔接：external fn 声明文件 = 纯签名产物（无字节码，实现是 dylib 懒加载）

## D4. Float 类型（历史：规划不实现；现已实现）

**结论（已过时，留档）**：Float 当时**不实现**，只修正文档；现已实现。

- 现状：Float 已落地——Val 表示就是 **NaN-boxing**（`ta.h` 的 tag 表，16-bit tag /
  48-bit payload），`ta_inline.h` 的 `val_is_float`/`val_to_double`、常量编码的
  float kind（`lib/bootstrap/bytecode.ta` 的 kind 6：装载期 `strtod` 一次），
  测试 `test/basic/float-arith.ta` / `float-specials.ta` 在跑，typecheck 走严格
  数值塔（`infer_num`，Int/Float 混算报错）。
- 当时的误判：以为"Int 是 48 位 tagged union、**不是 NaN boxing**、Float 暂无"
  （并据此改过 c-module.md）——现已全部过时。
- 当时的备选方案（留档）：**堆分配 double**（TAG_FLOAT → 堆指针，与
  TAG_STRING/TAG_BYTES 同模式，全精度；代价每次运算一次堆分配）；排除方案：
  TAG_FLOAT 48 位直接装 double（精度损失）、NaN boxing 重写全部 Val 表示
  （当时嫌破坏性大）——最终实际走的就是 NaN boxing。

## D6. char 字面量 = 码点 Int（语法糖）

**结论**：`'a'` 字面量 = Unicode 码点 Int（与 `97` 完全等价，零类型系统改动）。

- 现状：无 char 类型；`'` = quote 简写（lib 内 660 处，不能砍）
- gleam：有 Char 类型（UtfCodepoint）但**无字面量**，靠 `string.to_utf_codepoints` 构造
- 消歧：tokenizer lookahead——`'a'`（单引号+字符+收尾单引号）→ char 字面量；`'a`（无收尾）→ quote 简写
- 转义（`'\n'`/`'\\'`/`'\''`）复用 read_string_lit 转义解码
- 排除：独立 Char 类型 + 函数构造（重量级且不解决痛点）

## D7. GC 心智模型文档澄清（c-module.md §2/§3 已更新；其中 root 部分已被 D11 取代）

**结论**：纯文档修正，回答用户三个问题：

1. **符号表并发**（:67）：symbols 是 VM 级共享数组，`vm_intern_symbol` **无锁**（线性扫描+追加）；多 worker 线程下运行期并发 intern 存在 data race 窗口（重复 strdup/数组竞争）。实际风险小（符号集中编译期 intern）。C 模块应**初始化阶段预 intern**，运行期避免并发新建。**不加锁**（YAGNI，真出问题再说）。**已被取代**：符号表后来给 intern 加了 `vm->sym_lock`，读侧统一走 `vm_symbol_name`（PR #394）——TSAN 证明无锁读侧确实是 data race，且能把「旧数组 + 新计数」拼成越界读。
2. **C 里构造的 Val 怎么被 root 保护**（:76）：root = 进程 TA 栈 + gc_roots 数组；C 局部变量不可见。构造即返回安全**原理** = 构造函数先分配后写值，无「持有旧 Val 又分配」窗口。
3. **单次分配完下次分配前不触发 GC？**（:76）：**对**。GC 同步、仅分配时堆栈碰撞触发、per-proc 独立堆互不影响、无后台 GC 线程。风险只在**跨分配持有**。

## D8. 代码风格重构（主题 8，全做）

**结论**：else if **已支持**（澄清，不改）；三处重构全做（用户：代码整洁度是需要的）：

1. **parser.ta:202**：kw 处理嵌套 if → **扁平化 else if 链**（纯样式不动逻辑；不推 match——parser 主循环风险高）
2. **tokenizer.ta:113**：is_kw 的 str.eq 链（×11）→ **提取公共函数**（one_of/查表 contains）
3. **typecheck.ta:1984**：make_builtin_env 的 extend 嵌套 let → **表格驱动 alist 遍历**（与主题 1 的 http 删除一起做，避免两次动 extend 链）

三个重构都是不改语义的编译器改动 → 走 FIXED POINT 验证 + make test 100 绿。

## D9. 测试/文档疑问（主题 9）

**结论**：
1. **无注释能否推导出错误**（type-annot-errors.ta:42）：**不能**（实验证明：无注释 `map(inc, "nope")` 通过 exit=0，带注释才报 `cannot unify String with List(Int)`）。原因：match 推断不反推参数类型，参数无标注 = fresh var。**保持现状**（标注 = 显式检查点，光谱设计；lib 大量无标注函数，反推会全爆）
2. **类型大写是命名习俗**（type-annot-hof.ta:4）：**是**——gleam/OCaml/Haskell 惯例（类型构造器大写、变量/函数小写），tinyactor 沿用
3. **len/list_ref 文档残留**（layered-type-model.md:39/60，Copilot）：已确认 typecheck 无注册（已移除），**文档两处已删** ✓

## D10. check-modules.sh 删除（主题 10）

**结论**：删除 `tools/check-modules.sh`（用户明确「我不需要这种东西啊...这个方向就不对！」）。

- Copilot 两个 bug 属实（:48 PHANTOM grep 误匹配字符串字面量；:71 warn 布尔当计数永远显示 1）但**不修**——工具删除
- 职责承接：D1 的 external fn 声明文件机制（import 强制依赖 + 签名即文档）
- 删除面：tools/check-modules.sh + Makefile:76(.PHONY)/:161-162(target) + docs/c-module.md:142-147（「make check-modules」段落）

## 实现计划（全部主题对齐后，按依赖排序进 PR #15）

1. **P1 布尔逻辑 gleam 化**（D2）：`&&`/`||` tokenizer + 砍 and/or + if 严格 Bool + logic-and-or.ta 重写 + 负测试
2. **P2 char 字面量**（D6）：tokenizer lookahead 消歧
3. **P3 代码风格重构**（D8）：parser 扁平化 + is_kw 公共函数 + typecheck 表格化
4. **P4 external fn 声明文件**（D1）：typecheck 加载声明文件 + demo/http 迁移 + 删 http extend 行 + 删 check-modules
5. **P5 模块级编译 B1'**（D3）：模块产物 + 签名表 + import 链接（在 P4 声明文件机制上做）

每个编译器改动 commit：FIXED POINT VERIFIED + make test 100 绿。

已在 D2 覆盖：if 条件 typecheck 要求 Bool，非 Bool 编译期报错；运行时 `LOP_JIF` 的 falsy={nil,false} 语义保留（防御性）。

## 待对齐主题（review comments 剩余）

- 主题 3：Float 类型（NaN pointer 技巧、未来规划）
- 主题 4：GC 心智模型文档澄清（符号并发、root 原理）
- 主题 7：char 类型支持（tokenizer 数字比较）
- 主题 8：代码风格（else if、公共函数提取、表格驱动注册）
- 主题 9：测试/文档疑问（无注释推导、类型命名习俗、len/list_ref 文档残留）
- 主题 10：Copilot 代码问题（check-modules.sh PHANTOM grep 误匹配、warn 计数 bug）

## D11. GC 分配时就地收集 + per-proc 门 + arena 收集点增长（issue #136；#119 phase2）

**结论**：GC 的触发点从"每条指令边界的 `gc_pending` 检查"（`vm_run_proc` 循环顶）
改为**分配时**：`proc_heap_alloc` 在堆超过 `gc_trigger`（或 `TA_GC_STRESS` 要求）时
**就地**收集，但仅在 `Proc.gc_gate == 0`（"当前没有不可根化的活引用"）时。VM 主循环
内不再有任何 GC 检查。arena **经收集点增长**：起始 512 B 空转缓冲，首次堆分配切到
`TA_PROC_HEAP0`（512 B），之后逐次翻倍直到 `TA_ACTOR_HEAP` 上限（默认 64 MiB），由此
继续**不需要 rooting**：`gc_root_push`/`gc_root_pop`/`GC_ROOTS_SCOPE`/`Proc.gc_roots*`、
`proc_grow`、`gc_fixup_heap_pointers`（及其 `fixup_buffer`/`fixup_val_in_range`）依旧
不存在。

**安全点定义**（替代旧的"唯一 opcode 边界"）：

1. **门开时的分配点**：`proc_heap_alloc` 里 `gc_pending` 或堆超 trigger 且
   `gc_gate == 0` ⇒ 就地 `gc_collect`。GC 的 root 集**只有 TA 栈**，所以调用这个
   分配点的瞬间，该 proc 的所有活引用都必须在栈上（或在 gate 罩住、不会被收集的
   区域里）。
2. **门关时的延迟 + 补收**：无法满足上面前提的区段——把多个活堆引用放在 C 局部 /
   malloc worklist 里横跨分配（C 模块回调、`val_deep_copy` 的迭代 worklist、嵌套
   `val_pair` 链、将死的 proc）——用 `proc_gc_enter`/`proc_gc_leave` 把 `gc_gate`
   加/减一。门关时分配只置 `gc_pending`；门重新开为 0 且区段的活值已根化后，由
   `proc_gc_drain` 补收（如 `CALL → TAG_NATIVE → do_ccall` 的回调、`recv` 系列
   cfunc 在把结果压栈之后）。
3. **延迟收**：区段出来时若活值还没根化（`val_deep_copy` 的返回值、将死 proc 的堆），
   就不补收，让请求挂着——下一个门开的分配点的那次 `proc_gc_drain` 自然会消费它。

**能重写为栈纪律就不套门**：`OP_CONS` 过去先 `pop` 到 C 局部再 `val_pair`，现在改为
"先分配 → 再从栈槽 `proc_peek` 读 car/cdr → `sp += 2` → 压回新 pair"（GC 只转发栈
槽，按值读即安全）。`OP_CLOSURE`/`OP_PUSH_STRING` 本就"先分配、后从栈或字节码读"，
无需门；浮点字面量走常量区（装载期就折好了），运行期不分配，更无需门。

**一条保证**（仍成立）：**arena 不移动**。`Val` 是**绝对指针**，但 buffer 只允许在
`heap_ptr == 0`（无对象 ⇒ 无指针指向它）时扩容/搬迁，之后终生冻结。收集只是把存活
对象在两个半区间复制、并**转发 TA 栈**；因此指向堆内缓冲区的裸指针
（`char *` into `HeapString->data`）只要在安全点不在 C 局部里横跨分配，就仍然有效。
C 模块的"不需要 root"承诺不变：`do_ccall` 用门罩住整个回调，回调期间不发生
收集，回调返回后结果先压栈再补收。

**代价 / 取舍**（明确记录）：

- **栈/堆相撞不再靠 GC 救**：`proc_push` 撞上堆时只能扩栈（堆为空）或 **fatal**
  （堆非空）。这是刻意的——arena 已是全部可用空间，GC 也换不出更多。
- **arena 耗尽是 fatal**（`ta_arena_fatal`：打印占用明细 + `abort()`，rc 134），
  不再返回 `nil` 让程序带着半个结构继续跑。与 #129 的 procs[] 越界同一原则。
- **懒增长**：64 MiB × 1M idle actor 不可行，所以空转 actor 只占 512 B 空转缓冲，
  **首次堆分配**才切到 512 B 的 `TA_PROC_HEAP0`，此后只在收集点翻倍增长（收集必须
  搬家，只发生在 GC 门内）；不分配的 actor 永不增长。
- **存活集阈值**：`gc_trigger = 2 × 上次存活集`（下限 4 KiB，**无上限**——gc.c 注释
  明言「No ceiling」），收集后堆=存活集，余下留给栈与后续增长。默认 64 MiB 下实测
  `test/actor/million-actors.ta` 单 actor 峰值 32 KiB。
- 顺带修掉两个隐患：`gc_copy_obj` 增加**先检查后 memcpy** 的边界 fatal（旧代码在
  半区放不下时静默越界写坏堆）；删除每轮收集对整块 tospace 的 `memset`（读方只扫
  到 `gc_to_size`，分配槽位由 `proc_heap_alloc` 清零）——否则每轮收集都 touch 整个
  arena。

**影响面**：ta.h / ta_inline.h / gc.c / vm.c / val.c / scheduler.c / api.c /
lib/demo.c + `docs/c-module.md` §3 重写 + 新增
`test/crash/arena-exhausted.ta`（fatal 路径回归）；phase2 追加
`test/run_gc_tests.sh` 的 `TA_GC_STRESS=1` 轮（门纪律执行器）。

## D12. actor primitive 从专用 opcode 迁到 OP_BUILTIN 表（PR E / phase 4a+4b）

> **现状（后续重构已取代本节）**：`OP_BUILTIN` / `B_*` / `LB_*` / `do_builtin`
> 已整体退休。八个原语现在是宿主注册的裸名 cfunc，走
> `CALL → TAG_NATIVE → do_ccall`；recv 家族用 `vm_yield_recv` 在 `mbox_lock`
> 窗口内发布 `TA_YIELD_RECV`，由 `do_ccall` 收口阻塞现场。opcode 表只剩 Lisp
> 内核指令。本节保留为决策历史。

**结论（当时的设计）**：actor primitive 不是独立 opcode，而是 `OP_BUILTIN, id, n`（opcode 49）+
编译期固化的整数 `id`，由 `do_builtin`（`src/vm.c`）按 `LB_*` switch 分派。
**唯一的 id 空间是 `B_*`（`lib/bootstrap/compile.ta`）↔ `LB_*`（`ta.h`）**，
现存 8 个：`B_SELF / B_SPAWN / B_SEND / B_RECV / B_RECV_AFTER / B_RECV_PEEK /
B_RECV_COMMIT / B_MONITOR`（`spawn_main` / `spawn_clos` 随 lispvm 替换一并消失）。
分派分两层：

- **纯处理器**：`recv_peek / recv_commit / recv_after / monitor` 这 4 个会阻塞的，
  落在 `builtin_table[]`（`src/builtin.c`，按 `BUILTIN_*` 索引），`do_builtin`
  借道它；
- **VM 原生**：`self / spawn / send / recv` 各自实现（`src/vm.c`）。

指令编码：

```
OP_BUILTIN id n        // id = B_* 下标；n = 实参数。spawn 的实参就是栈上/acc 里的
                       // 函数值（闭包），没有额外的 fn_id 操作数
```

**动机**：

- **这些原语都在冷路径上**：一次 actor 调用（spawn / send / recv / monitor）本来就
  远贵于一次间接调用——它们要碰 scheduler、mailbox、可能阻塞整个 proc。为它们各留
  一个 opcode，收益只体现在"省掉一层间接调用"，而那层调用的成本相对原语本身可以
  忽略。
- **opcode 是"最贵的一种扩展点"**：每加一个 opcode 要同步维护多处镜像——
  现行只剩一处：`lib/bootstrap/compile.ta` 的 `const OP_*`（编码权威）↔ `ta.h`
  的 `LOP_*` 枚举，由 `tools/check_opcode_mirrors.py` 把守。更早的镜像
  （`codegen.ta` 镜像常量、`vm.c dispatch_table[]`、`api.c instr_len[]`、
  原语的 `B_*`↔`LB_*` id 链）已随 `codegen.ta` 删除、VM 重构与 actor 原语改
  cfunc 一并消失。
  而 primitive 的集合还在长（`monitor`、
  `recv_after` 都是后加的），每加一个就动一次这套镜像，冲突面大且容易漏。
- **让热路径保持"全是便宜指令"**：dispatch 表里现在只剩 cons/car/cdr/类型判断/
  算术/跳转/调用，每条都确实比一次间接调用便宜。

**代价 / 取舍**（明确记录）：

- **多一层间接调用**（当时只落在 `builtin_table[]` 的那 4 个）：每条原语指令多一次
  `builtin_table[id]` 查表 + 间接调用，以及 `OP_BUILTIN` handler 里一次 SP 回写/重载。
  `self / spawn / send / recv` 直接是 `do_builtin` 的 switch 分支，没有额外间接调用。
  冷路径上不可测。
- **当时的 id 链已整体消失**：`B_*`（`compile.ta`）↔ `LB_*`（`ta.h` 的
  `do_builtin` 标签）那条手写 id 契约、`builtin_table[]`（`src/builtin.c`）与
  `BuiltinId`（`ta.h`）都随原语改 cfunc 退休了 —— 原语现在就是普通 cfunc，
  靠名字在 `vm_register` 里注册。所以 `check_opcode_mirrors.py` 只剩
  `OP_*`↔`LOP_*` 一份镜像要看守（原话「旧模式下契约是隐式的（opcode 号本身
  就是身份）」只作历史记录）。
- **编号留洞**：删掉的编号**不回收**。活着的编号空间只有一份（`lib/bootstrap/compile.ta`
  的 `const OP_* = N` 是权威，`ta.h` 的 `LOP_*` 是逐条镜像），洞就用
  `LOP_RESERVED_28` 这种具名占位符钉住 —— 好处是幸存编号一个都不动，已入库的
  `lib/bootstrap.tabc` 种子（自举输入）不会被静默指错；命中留洞等于未定义 opcode，
  与越界 opcode 走同一条 unknown-opcode 报错路径。
  actor 原语退休时占的那 9 个编号（34-40 / 42 / 48）**只存在于历史编号空间**：
  它们从没进过现行 `LOP_*` 编号（那一段早被融合指令占了），所以没有对应的
  占位符要留，这段历史只在本文件里。（原先 `ta.h` 还有一个与 `LOP_*` 平行的
  旧 `OpCode` 枚举记着这些洞，两套编号早已漂移成互相矛盾的错值 —— 已删除。）
- **`.tabc` 版本 v2 → v3**（当时的机制）：v2 镜像里原语还是独立 opcode，v3 VM
  无法解释它，当时的 loader **直接拒绝**非 v3（错误信息写明版本号）。**现行
  `src/main.c` 已无版本检查**（grep 无 v3/version/magic/format 报错文本），版本
  检查随旧 loader 一并删除。这也是 v1/v2 兼容代码路径彻底失效的分界点。

**新 opcode 的准入门槛（本决策之后的规则）**：加 opcode 必须满足
**(a) 在每条指令都跑的热路径上，且 (b) 明确比一次间接调用更便宜**（带内联的
一两个字节操作、单次数组索引/算术、无函数调用的栈操作）。不满足就别加 opcode：
注册成 cfunc（`vm_register`，走 CALL → TAG_NATIVE → do_ccall，原语就这么来的）
—— 它不占 opcode 编号，也就没有需要同步维护的镜像。
反例即本次迁走的 9 个原语（冷、且重）；正例是留在 opcode 里的
cons / car / cdr / 类型判断 / 算术。

**影响面**（当次 PR 的改动清单，历史记录）：`ta.h`（枚举改名 + 保留 9 个洞）/
`src/vm.c`（删 9 个原语的独立 handler，保留 `OP_SELF`/`OP_BUILTIN` 与其 path）/
`src/api.c`（`rebase_code` 删 `OP_SPAWN*` 分支）/ `docs/ta-language-spec.md` 不变
（语法没动，只动了字节码编码）。`.tabc` 版本号与版本检查（原 `ta.h`/`api.c`）、
`lib/bootstrap/codegen.ta` 及其 `emit_builtin`/`serialize_tabc` 均已随后续重构删除，
不在现行代码中。

## D13. 内建类型名统一大写（类型 vs 类型变量的唯一定则）

**结论**：所有内建类型名统一为**首字母大写**——`Int`、`Float`、`String`、`Bool`、
`Symbol`、`Pid`、`List`、`Pair`（内部 base 类型 `Nil`、`Never` 同样上移）。类型位置的
命名规则收敛为**唯一一条、无例外**：

> 类型位置上的**首字母大写**标识符 = 具体类型（内建类型或已声明 ADT 名）；
> **首字母小写**标识符 = 类型变量（隐式多态）。

不做兼容层、不保留旧拼写（语言尚未 1.0 GA，不为历史做法背包袱）。

**理由**：认知负担要最低，规则就不能有例外。此前只有 `Pid` 是特判——parser 同时接受
`'pid` 与 `'Pid`（typecheck 里 4 处 `if f == 'pid` / `if f == 'Pid'` 分支），而
`int`/`string`/`bool`/`float`/`symbol`/`pair` 一律小写。用户读到 `Pid` 以为"大写即类型"，
再用 `Int` 就报错——规则有洞，认知成本高。改后 `Xxx` 恒为具体类型、`xxx` 恒为类型变量，
与 ADT（`type Color { Red }`）/ 类型参数（`type MyList(a) {...}`）的既有大写约定天然一致。

**实现**（分层，落在编译器层，不碰 VM）：

- `lib/bootstrap/typecheck.ta`：base 类型符号改名（`'int`→`'Int` 等），并把原先
  分散的 `'pid`/`'Pid`、`'int`/`'string`… 特判**折叠**为统一的"大写名 = 具体类型、
  小写名 = 类型变量（查 param_map）"判定（`is_uppercase_sym` / `t_base`），特判分支净减。
- `lib/bootstrap/modsig.ta`：签名格式版本 `TASIG1`→`TASIG2`。类型表示变了，必须让
  旧 `.build/modules/*.sig` 缓存失效（否则叶子模块会复用旧编译器写下的签名，出现
  "cannot unify Bool with bool" 这类鬼影）。
- `lib/bootstrap.tabc`：`make bootstrap` 重生成（fixed point 校验通过）。
- 下游：`lib/*.ta` 注解、`test/compiler/parser-ast.ta` 期望（带标签字段类型经
  `parse_expr` 编成 `(quote Int)`，与用户 ADT 字段同形）、`tools/kernfuzz/tafuzz_gen.ta`
  产出、`test/kernfuzz-frozen/` 快照与 tc-negative、`docs/ta-language-spec.md`。

**取舍**：用标识符大小写承载"具体类型 vs 类型变量"的语义（同 Rust/OCaml 的
`Vec<T>` vs `'a`），代价是"改类型名要动源码全量注解"——一次性成本，换永久的一致性。

## D14. GC 半空间 ping-pong 复用（issue #413）

**结论**：collection 后旧 fromspace 不再 `free`，留作下一次的 tospace（两块缓冲
ping-pong，按需 `realloc` 增长；`proc_die` / `vm_free` 已有的 `free(p->gc_to)` 路径
顺势成为必要的释放点）。

**理由（Linux/glibc 实测，16 核，vs-go 基准 30s / c=16 / 80-20 mix）**：

- churn 的真实成本被低估、复用的内存代价被高估。glibc 的 dynamic mmap threshold
  适应后，稳态 churn 并无 mmap/munmap syscall（strace：50000 次收集 16 个 syscall），
  成本全在 calloc 对复用堆内存的重新清零（≈ memset 整个 arena）——微基准 512KB
  arena：10.6 µs/次 vs 复用 4.0 µs。
- 「复用让 footprint 翻倍」在 Linux 上方向相反：churn 模式每次 free 的块留在各线程
  arena 的 free list 里不还 OS、且阻止堆顶 trim；复用模式 collection 后 malloc 静默。
  实测 8 worker 稳态 RSS 13.5 → 8.5 MB（−37%），峰值 HWM 25.8 → 18.8 MB（−27%），
  吞吐 4211 → 4258 req/s（+1%）。1M idle actor 无代价（idle actor 永不收集，
  没有 tospace；807,252 → 807,224 KB）。
- macOS 上（issue #413 的原始测量）复用确实翻倍 footprint（27 → 42 MB），但吞吐
  同样 +1%；若 macOS footprint 成为实际痛点，再按「arena 小于阈值才复用」细化。

**安全性**（为何逻辑空即够，无需物理清零）：分配槽位由 `proc_heap_alloc` 逐 slot
`memset` 清零；`gc_scan_tospace` 只扫 `[0, gc_to_size)`；栈区整段 memcpy；
`resource_release_space` 在旧块 detach 后、复用指派前跑。越过 live 区的陈旧内容
（含 `FLAG_FORWARDED` 位）永不被读。`make test` 全绿。

## D15. ADT 构造子的值表示：cons 链 → 带标签元组（TASIG3）

**结论**：带参构造子 `Ok(v)` 的源层编码从 `(cons (quote Ok) (cons v nil))` 改成
`(tuple (quote Ok) v)`；零参构造子不变（仍是裸符号 `'Red`）。模式侧 `Ok(x) ->`
同形，parser 只发射这一种形状，两个后端（宿主 codegen 与 `.kl`→`compile.ta`）
都只认 `tuple` 这一种形状。`cons(a, b)` 与方括号模式不动——它们是数据形状，
不是构造子。

**理由**（为什么不是"给 cons 链加个标志位"，而是换一种 heap kind）：

1. **pair 编字段把「几个字段」和「链尾」绑成了一件事**：arity 只能靠末尾的 `nil`
   钉死，取第 k 个字段是 k 次 `cdr`。元组是定长扁平，`tuple-ref` 是 O(1)，而
   arity 直接是值的形状——不需要任何"钉死"的约定去维护。
2. **cdr 位置的类型语义是 `List(a)`**（`cons : a -> b -> b`）。ADT 字段走 cdr 就等于
   让"构造子恰好长得像异构列表"这个巧合承担类型语义，此后任何针对 cdr 的收紧都会
   误伤 ADT。把两种值分开后，`List` 继续是 cons 链，ADT 是 tuple，各自演化。
3. **判别退化为一次取值 + 一次符号比较**：原来是"首元素是不是 `(quote Name)` 列表"，
   现在是"第 0 槽是不是符号 `'Name`"（`tuple-ref` + `eq`）。lower 期的 match desugar
   因此不再需要沿链摊平，构造子臂与列表臂在 AST 上第一次长得不一样。

**影响面**：

- VM 第二种 heap kind：`TAG_TUPLE=0xFFFD` + `HeapTuple` + 4 个 opcode
  （`LOP_TUPLE` / `LOP_TUPLE_REF` / `LOP_TUPLE_LEN` / `LOP_TUPLEP`）。`TAG_LAST`
  随之上移——0xFFFE/0xFFFF 仍在 float 区，tag 表已经满了。
- 编译器层：parser（构造/模式/pipe 三个发射点）、typecheck（`Ty` 的 codec 与
  穷尽性检查）、lower-ast（`ctor_test` / `ctor_bind` / `fields_*`）、modsig
  （签名格式 `TASIG2`→`TASIG3`，理由同 D13：旧 `.build/modules/*.sig` 必须失效）。
- 库层：`lib/html.ta` / `lib/json.ta` 的访问器改用 `tuple-ref`，`lib/str.c` 的
  `str_parse_float` 返回 2 槽元组。
- `test/compiler/parser-ast.ta` 期望、`test/kernfuzz-frozen/` 快照随之重生成。

→ 已落地（E 系列）：`cons : a -> List(a) -> List(a)`，同时退掉内置 `Pair`、
`pair?` 改名 `cons?`——收紧后 `pair?` 只剩「是不是 cons cell」一个语义，
旧名字是点对时代的遗留。异构记录一律用声明 record / ADT。

C 侧 DOWN 消息原先也是唯一没跟着改的例外（`['DOWN, ref, pid, reason]` cons 链）。
现在已迁到 `lib/down.ta` 的 `down.Down(ref, pid, reason)` ADT：`src/scheduler.c`
与 `src/builtin.c` 用 `val_tuple_new` 直接构造，reason 为 `down.Normal` /
`down.Noproc` / `down.Other(String)`。运行期错误原因在 VM 里是内部符号，
跨消息边界转成 String——Symbol 是语言机制，不是通用数据。

## D16. records = 带标签的单变体 ADT（TASIG4）

**结论**：`type Point { Point(x : Int, y : Int) }` 里的字段名是**声明期标签**，调用处
可以写 `Point(x: 1, y: 2)`（全标签，顺序随意）或 `Point(1, 2)`（全位置），更新写
`Point(..p, y: 9)`（拷贝 `p`，只改给定字段）。**值的表示一点没变**——还是 D15 的带
标签元组 `(tuple (quote Point) 1 2)`；位置版、标签版、乱序标签版编出来的 `.kl` 与
字节码**逐字节相同**。标签不参与模式匹配（`Point(a, b) ->` 仍按位置），不进 `.kl`，
不新增 opcode。

**理由**：

1. **不加第二种值形状。** record 不是新类型，是单变体 ADT 的一种读法：字段名写在
   声明里，名字↔槽位的对应是**编译期的表**，运行期只有 tuple。若为 record 另造一个
   heap kind，「`Point`」与「同形的单变体 ADT」就成了两种东西，所有访问函数都得先
   问一句「这是哪个」——而它们本来就该是同一个。
2. **标签只从声明来，不从调用处来。** 调用处的名字必须是声明里有的，否则拼错无人能
   查（`Point(x: 1, z: 2)` 必须报错）。这也决定了表的来源：字段表从 typedecl 环境项
   扫出来（`typecheck.ctor_label_tables`），不从推断输出里捡——被签名缓存跳过的模块
   没有推断输出，只有声明。
3. **一次调用要么全位置要么全标签。** 混写时「第 2 个位置参数是哪个字段」只能数位置，
   而位置本来就没有名字——那正是改成标签想躲开的东西。禁掉混写不损失表达力（两种
   写法的产物逐字节相同），却省掉一条让人半懂不懂的规则。
4. **标签可选 = 零迁移。** 没写标签的字段在声明里就是 `nil` 占位，走完全相同的代码
   路径；库里既有 ADT 一行没动。
5. **只能在 typecheck 做。** 更早（parser）拿不到声明表；更晚（lower）就要求 VM 与
   两个后端认识这个 form。所以 `('ctor.labels …)` 只活在 typecheck 与 driver 之间，
   由 driver 的 `expand_records` 在 **typecheck 之后、lower-ast 之前**换成 tuple
   ——「语法糖在 lower 之前消失」这条线守住了，D15 的两个后端一行没改。
6. **缺字段是编译期错（E0007），不是运行期空槽。** tuple 定长扁平：少给一个字段若
   默默补 `nil`，`match` 会不报错地取到错值。多给、少给、给不存在的标签、给无字段
   的构造子 `A(..b)`，四种各有一条负例。

**影响面**：

- tokenizer：`..` 一个 token `spread`（标识符可以从含 `.` 的字符集里延续，但永不以
  `.` 开头，所以独立 `..` 无歧义；单个 `.` 仍报 unknown）。
- parser：声明里的字段编码成 `(label type)` 真 2-list；带标签/带 base 的调用发射
  **唯一一种**新形状 `('ctor.labels (quote R) <base|nil> ((label expr) …))`，位置调用
  一个字节没变。
- typecheck：typedecl 环境项从 3 元组变 4 元组（`name typedecl variants label-tables`）；
  标签查表、乱序重排、`..base` 的 base 推断与字段覆盖全套检查。
- driver：`expand_records` / `expand_records_forms` 展开成
  `(let (#r base) (tuple (quote R) … (tuple-ref #r i)))`；临时名固定为 `#r`
  （`driver.ta` 的 `RECORD_BASE`，`#` 不在 `is_ident_char` 里，用户写不出来；内层
  `let` 在外层 body 之外才被读，嵌套更新不需要 gensym）。
- 签名格式 `TASIG3`→`TASIG4`（理由同 D13/D15：旧 `.build/modules/*.sig` 必须失效，
  否则字段表凭空消失）。
- 测试：`test/basic/record-labels.ta` 正例 + 4 个行为负例 + 1 个 parse 负例、
  `parser-ast.ta` 正例、快照重生成；`docs/ta-language-spec.md` 同步。

**没有跟着改的**：

- **`.field` 字段访问**：`p.x` 与既有的 `mod.name` 在语法上撞车，得先定一条规则
  （候选：driver 本来就知道 import 别名，别名之外的 `a.b` 当字段访问），属于独立的
  一步。在那之前读字段只能 `match`——这是当前最刺眼的缺口，已记进 `docs/ux-log.md`。
- **标签不进模式**：`Point(x = a)` 这种按名解构没做。模式一侧已有位置绑定，再加一套
  按名绑定会同时引入「能不能混」和「重不重复」两个问题。
- **`..rest` 模式**（解构时忽略若干字段）同上，没有需求驱动先不做。

## D17. 并发安全权威门 = Linux TSAN CI（issue #622）

**结论**：并发安全验证的权威门是 ci.yml 的 `tsan` job（`ubuntu-latest`，`make
test-tsan-ci`）。**本机 macOS 的 TSAN 结果不可信，两向都不可信**：

- macOS 的 TSAN 运行时（compiler-rt）在多线程首次 TLS 实例化 / 信号路径上会
  集体饿死在全局 `SlotLock`（栈里没有竞争对，plain 构建不挂死），属 llvm 已知
  问题族——详见 issue #622 的两次实证。
- 所以本机 macOS 上「TSAN 全绿」不能当作并发安全的证明；反过来「TSAN 挂死」
  也不能当作被测代码有 bug 的证据。**本机 TSAN 挂了先怀疑运行时，别先怀疑
  自己的改动**；权威结论看 CI 的 `tsan` job（Linux libtsan 没有这条问题）。

**落地物**：

- `make test-tsan-ci`：TSAN=1 构建 + 按「并发相关优先」裁剪的 runner 子集
  （basic / gc / actor / module），裁剪理由写在 Makefile 目标注释里——CI job
  墙钟预算 ~20 分钟，全量 SANITIZER_RUNNERS 在 TSAN 下必然超预算。
- `tsan` job 里的 race probe：编译一个故意有 data race 的微型程序，断言同款
  `TSAN_OPTIONS` 下退出码非 0。这是门的负例自证——TSAN 静默失效（运行时缺失、
  环境变量没传到子进程）会让 suite 永远绿，probe 红 = 检测确实活着。
- `TSAN_OPTIONS=halt_on_error=1:exitcode=66`：只收紧（见到竞态立即非零退出），
  不放松（不关检测项、不加玄学参数）。

**不做**：不在 macOS 上「修」TSAN 运行时（改参数盖盖子、加 sleep/重试都是
拿症状当病治）；不为绕开 #622 减少并发测试覆盖（多线程用例一条不 skip）。
