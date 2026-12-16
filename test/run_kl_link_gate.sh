#!/bin/bash
# run_kl_link_gate.sh — 步 2 回归门：链接 == 整 .kl 逐字节 + --from-kl 闭环。
#
# 对每个程序单元（driver 闭包 + 每个 lib / lib/bootstrap 单元各自成程序 + 一个
# 生成的消费级大闭包，见 gen_big_closure）：
#   1. --emit-kl-dir 写逐模块 .kl + manifest；同源 --emit-kl 写整 .kl；
#      两个 .tabc 产物必须逐字节一致（分块发射不参与编译，G-C 同款判据）。
#   2. --link-kl 按 manifest 顺序拼接 -> linked.kl，与整 .kl **逐字节** cmp。
#      任何跨块 lower 耦合（const 出口、main 调用位置等）被破坏时这里先红。
#   3. --from-kl 闭环：linked.kl 与整 .kl 各自编 .tabc，两者逐字节一致。
#
# 单元之间互不相干（各自一棵临时树、各自一棵 sig cache），所以摊到 TEST_JOBS
# 个 worker 上并发（见 test/pool.sh）。单单元要 5 次 tavm 编译，driver 闭包那
# 一个就要 30s，串行跑等于把另外七个核晾着。判定仍是「一声不响 = 通过」：
# 失败才往自己的 log 里写，汇总时按单元顺序重放——输出时序与串行一致。
#
# sig cache 用每单元独享的目录（热 cache 跳过 typecheck 不影响本门的逐字节
# 比较对象——比较的都是同一编译器的产物；共享目录则会让并发 worker 写同一
# 个 <name>-<key>.sig，而 modsig.sig_store 的 file.write 不是原子的）。

set -e
cd "$(dirname "$0")/.."
. "$(dirname "$0")/pool.sh"

BC=lib/bootstrap.tabc
WORK=$(mktemp -d "${TMPDIR:-/tmp}/klgate-work.XXXXXX")
OUT=$(mktemp -d "${TMPDIR:-/tmp}/klgate-out.XXXXXX")
trap 'rm -rf "$WORK" "$OUT"' EXIT

# check_unit <src>：跑完一个程序的 3 步闭环。通过 = 不输出、返回 0；
# 失败 = 打 FAIL 行 + log 头 4 行、返回 1（pool_run 把每个单元的输出截到
# $OUT/<序号>.log）。
check_unit() {
  local src="$1"
  local name dir
  name=$(basename "$src" .ta)
  dir="$WORK/$name"
  mkdir -p "$dir"

  # 1. 逐模块发射 vs 整发射：编译产物必须不变
  # 本门编的全是**安装树**单元（driver 自举 + lib/*.ta 内核/标准库）：根由入口
  # 文件位置决定（= 本仓库），与 cwd / 环境变量无关——同 Makefile 的
  # bootstrap 站点 / tinyactor 的 ensure_tavm_driver。
  #
  # 两条发射路径是**同源两次独立编译**（这正是本步要比的东西），彼此不依赖，
  # 所以并行跑：driver 闭包一次编译就差 10s，串行两次就把木桶钉死在单核上。
  # 各用一棵 sig cache：并发写同一个目录会撞到 modsig.sig_store 的非原子
  # file.write（见文件头）。
  local p1 p2 ok1=0 ok2=0
  ./tavm -q "$BC" --emit-kl-dir "$dir" "$src" "$dir/prog.tabc" "$dir/cache1" > "$dir/emit.log" 2>&1 & p1=$!
  ./tavm -q "$BC" --emit-kl "$dir/whole.kl" "$src" "$dir/prog2.tabc" "$dir/cache2" > "$dir/emit2.log" 2>&1 & p2=$!
  wait "$p1" || ok1=1
  wait "$p2" || ok2=1
  if [ "$ok1" -ne 0 ]; then
    echo "FAIL emit-kl-dir $src"; head -4 "$dir/emit.log"; return 1
  fi
  if [ "$ok2" -ne 0 ]; then
    echo "FAIL emit-kl $src"; head -4 "$dir/emit2.log"; return 1
  fi
  if ! cmp -s "$dir/prog.tabc" "$dir/prog2.tabc"; then
    echo "FAIL compile-changed $src (emit-kl-dir 不该影响编译产物)"
    return 1
  fi

  # 2. 链接 == 整 .kl 逐字节
  local args="" f
  while IFS= read -r f; do
    args="$args $dir/$f"
  done < "$dir/manifest"
  if ! ./tavm -q "$BC" --link-kl "$dir/linked.kl" $args > "$dir/link.log" 2>&1; then
    echo "FAIL link-kl $src"; head -4 "$dir/link.log"; return 1
  fi
  if ! cmp -s "$dir/linked.kl" "$dir/whole.kl"; then
    echo "FAIL link-ne-whole $src (linked .kl != whole .kl)"
    return 1
  fi

  # 3. --from-kl 闭环：两条 .kl 路产物一致（同样是两个互不依赖的编译，并行）
  ./tavm -q "$BC" --from-kl "$dir/linked.kl" "$dir/fromlink.tabc" > "$dir/fk1.log" 2>&1 & p1=$!
  ./tavm -q "$BC" --from-kl "$dir/whole.kl" "$dir/fromwhole.tabc" > "$dir/fk2.log" 2>&1 & p2=$!
  ok1=0; ok2=0
  wait "$p1" || ok1=1
  wait "$p2" || ok2=1
  if [ "$ok1" -ne 0 ]; then
    echo "FAIL from-kl(linked) $src"; head -4 "$dir/fk1.log"; return 1
  fi
  if [ "$ok2" -ne 0 ]; then
    echo "FAIL from-kl(whole) $src"; head -4 "$dir/fk2.log"; return 1
  fi
  if ! cmp -s "$dir/fromlink.tabc" "$dir/fromwhole.tabc"; then
    echo "FAIL fromkl-mismatch $src"
    return 1
  fi
}

# ---------------------------------------------------------------
# 消费级大闭包（#511）
# ---------------------------------------------------------------
# 上面的单元最大的也只是 driver 闭包（~8k 行），而 #511 要守的是「闭包总行数
# 线性」那条路：24 MiB 的墙只有真实规模才撞得到，小的单元撞不到也守不住。adme
# （26 模块 / 12,967 行）是仓库外项目、CI 不可复现，所以这里在临时树里**生成**
# 一个同规模的等价闭包（26 模块 / 12,096 行 / 26×52 个函数）：跨模块 import +
# 跨模块 const（`m3.K3`）+ 记录构造/字段读 + ADT match + 匿名函数 + 字符串/整数
# 常量池 + 尾递归。逐块编译会切到的每一处都在里面，只是体积到了消费级。
#
# 生成器只靠 printf，逐字节确定；生成物只活在 $WORK 里（本地临时树，不入库）。
# 行数由 gen_big_closure 自己断言，生成退化时这里先红而不是静默变弱。
gen_big_fn() {
  local i="$1" j="$2" prev="$3"
  case $((j % 6)) in
  0)
    printf 'pub fn s%s_%s(x : Int) -> Int {\n  let a = x * %s + K%s\n  let b = a - 3\n  let c = if b > 50 { b - 50 } else { b + 1 }\n  let d = c * 2\n  let e = d + %s\n  if e > 200 { e - 200 } else { e + 7 }\n}\n\n' \
      "$i" "$j" $((j + 2)) "$i" "$j"
    ;;
  1)
    printf 'pub fn g%s_%s(t : T%s) -> Int {\n  match t {\n    A%s(p, q) -> {\n      let u = p + q\n      let v = u * %s\n      v + %s\n    }\n    B%s(s) -> {\n      let n = str.length(s)\n      n * 2 + %s\n    }\n  }\n}\n\n' \
      "$i" "$j" "$i" "$i" $((j + 2)) "$j" "$i" "$j"
    ;;
  2)
    printf 'pub fn r%s_%s(n : Int) -> Int {\n  let p = P%s(x: n + %s, y: n - %s)\n  let q = P%s(x: p.x * 3, y: p.y - 1)\n  let s = q.x + q.y\n  if s < 0 { 0 - s } else { s }\n}\n\n' \
      "$i" "$j" "$i" "$j" "$j" "$i"
    ;;
  3)
    printf 'pub fn t%s_%s(n : Int) -> String {\n  if n <= 0 {\n    "s%s_%s" <> str.from_int(%s)\n  } else {\n    t%s_%s(n - 1) <> "!"\n  }\n}\n\n' \
      "$i" "$j" "$i" "$j" "$j" "$i" "$j"
    ;;
  4)
    printf 'pub fn c%s_%s(x : Int) -> Int {\n  let f = fn(y) { y * %s + K%s }\n  let g = fn(z) { f(z) + %s }\n  let h = if x > 10 { f(x) } else { g(x) }\n  h + %s\n}\n\n' \
      "$i" "$j" $((j + 3)) "$i" "$j" "$j"
    ;;
  5)
    if [ "$i" -gt 0 ]; then
      printf 'pub fn x%s_%s(n : Int) -> Int {\n  let a = m%s.x%s_%s(n)\n  let b = m%s.s%s_0(n)\n  let c = base%s(n)\n  a + b + c + %s\n}\n\n' \
        "$i" "$j" "$prev" "$prev" "$j" "$prev" "$prev" "$i" "$j"
    else
      printf 'pub fn x%s_%s(n : Int) -> Int {\n  let a = s%s_0(n)\n  let b = base%s(n)\n  let c = a + b\n  c + %s\n}\n\n' \
        "$i" "$j" "$i" "$i" "$j"
    fi
    ;;
  esac
}

# gen_big_closure <dir> — 在 <dir> 下铺一棵 26 模块的树（<dir>/vendor/gen511/lib
# + <dir>/main.ta）；根 = <dir>（它自己有 vendor/），tinyactor 树链接回本仓库。
# 返回生成的总行数。
gen_big_closure() {
  local dir="$1" mods=26 fns=52 m j f prev last
  mkdir -p "$dir/vendor/gen511/lib"
  ln -sfn "$PWD" "$dir/vendor/tinyactor"
  for ((m = 0; m < mods; m++)); do
    f="$dir/vendor/gen511/lib/m$m.ta"
    prev=$((m - 1))
    {
      printf '// gen511:lib/m%s — generated large-closure corpus (test/run_kl_link_gate.sh).\n' "$m"
      printf 'import "tinyactor:lib/str"\n'
      if [ "$m" -gt 0 ]; then
        printf 'import "gen511:lib/m%s"\n\n' "$prev"
      else
        printf '\n'
      fi
      printf 'const K%s = %s\n\n' "$m" $((m * 7 + 3))
      printf 'type P%s { P%s(x : Int, y : Int) }\n' "$m" "$m"
      printf 'type T%s { A%s(Int, Int); B%s(String) }\n\n' "$m" "$m" "$m"
      printf 'pub fn base%s(x : Int) -> Int { x + K%s }\n\n' "$m" "$m"
      for ((j = 0; j < fns; j++)); do
        gen_big_fn "$m" "$j" "$prev"
      done
    } > "$f"
  done
  last=$((mods - 1))
  {
    printf '// gen511:main — entry of the generated large-closure corpus.\n'
    printf 'import "gen511:lib/m%s"\n\n' "$last"
    printf 'fn main() {\n'
    printf '  let v = m%s.x%s_5(3) + m%s.s%s_0(2) + m%s.r%s_2(4) + m%s.c%s_4(5) + m%s.g%s_1(m%s.A%s(1, 2))\n' \
      "$last" "$last" "$last" "$last" "$last" "$last" "$last" "$last" "$last" "$last" "$last" "$last"
    printf '  print(str.concat(m%s.t%s_3(4), str.from_int(v)))\n}\n' "$last" "$last"
  } > "$dir/main.ta"
  find "$dir" -name '*.ta' -exec cat {} + | wc -l | tr -d ' '
}

BIG="$WORK/big-511"
big_lines=$(gen_big_closure "$BIG")
if [ "$big_lines" -lt 10000 ]; then
  echo "FAIL gen-big-closure: 只生成 $big_lines 行（期望 ≥ 10000）"
  exit 1
fi

units=(lib/bootstrap/driver.ta lib/*.ta lib/bootstrap/*.ta "$BIG/main.ta")
pool_run "$(test_jobs)" "$OUT" check_unit "${units[@]}"

fail=0
for i in "${!units[@]}"; do
  if [ -s "$OUT/$i.log" ]; then
    cat "$OUT/$i.log"
    fail=$((fail + 1))
  fi
done

echo "kl link gate: ${#units[@]} programs (emit/link/cmp/from-kl closed loop)"
if [ "$fail" -gt 0 ]; then
  echo "KL LINK GATE FAILED: $fail program(s)"
  exit 1
fi
echo "KL LINK GATE PASSED"