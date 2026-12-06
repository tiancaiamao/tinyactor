#!/bin/sh
# install.sh — 把 tinyactor 的某个 ref 一键装成本机版本私有安装根（多版本并存）。
#
# 用法: scripts/install.sh [ref] [PREFIX]
#   ref    默认 HEAD。commit sha（全/短均可，但需本地可解析——短 sha 先在本地
#          仓库解析成全 sha 再向远端浅取）、分支名或 tag 名。
#   PREFIX 默认 $HOME/tools/ta-<sha 前 7 位>。一个版本一个目录，互不覆盖；
#          已存在的同名根会被原地更新（幂等重装）。
#
# 实现：不动当前 checkout——为该 ref 建一棵临时 detached worktree，在里面
# make（对象文件全新，版本戳不会吃到旧 main.o 的过期烙印），install 完即删。
#
# 装完之后项目侧的标准钉法（见 README「钉工具链」节）：
#   tinyactor.deps 写  tinyactor  git+<url>  <40位sha>
#   → tinyactor vendor 解析并写入 tinyactor.lock
#   → make TINYACTOR=$PREFIX/tinyactor（或 vendor 后 make -C vendor/tinyactor）
#
# 已知边界：deps 第三列必须是 40 位全 sha（vendor 把短 sha 当分支名处理，见
# run_cli_tests.sh「deps 第三列直接写 40-hex sha」节）；本脚本装完时打印全
# sha，直接复制即可。

set -e

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
REF=${1:-HEAD}
PREFIX=${2:-}

FULLSHA=$(git -C "$REPO" rev-parse --verify --quiet "$REF^{commit}") || {
    # 本地解析不了（可能是远端分支/tag）：先 fetch 再试一次。
    git -C "$REPO" fetch origin "$REF" >/dev/null 2>&1 || true
    FULLSHA=$(git -C "$REPO" rev-parse --verify --quiet "$REF^{commit}") || {
        echo "install.sh: 无法解析 ref '$REF'（本地与 origin 都没有）。" >&2
        echo "install.sh: 短 sha 需先存在于本地仓库（本机曾 checkout 过）；" >&2
        echo "install.sh: 远端分支/tag 可直接写名字。" >&2
        exit 1
    }
}
SHORT=$(printf '%s' "$FULLSHA" | cut -c1-7)
PREFIX=${PREFIX:-$HOME/tools/ta-$SHORT}

WT=$(mktemp -d "${TMPDIR:-/tmp}/ta-install-$SHORT.XXXXXX")
cleanup() { git -C "$REPO" worktree remove --force "$WT" >/dev/null 2>&1 || rm -rf "$WT"; }
trap cleanup EXIT

# 浅取目标 commit（GitHub 默认放行 uploadpack.allowAnySHA1InWant）到临时
# worktree，保证构建产物（含版本戳）只属于这个 ref。
git -C "$REPO" worktree add --detach "$WT" "$FULLSHA" >/dev/null
make -C "$WT" >/dev/null
make -C "$WT" install PREFIX="$PREFIX"

GOT=$("$PREFIX/tinyactor" --version 2>/dev/null | head -1)
# 自检只钉死前缀 tavm <sha7>：ABI/BC 版本号会随上游 bump，硬编码完整串会让
# 每次版本升级都误报 stamp bug。sha 对了即 stamp 对了（stamp 就是短 sha）。
case "$GOT" in
    "tavm $SHORT "*)
        echo "installed: $PREFIX ($GOT)"
        # 钉法行给真实 URL（deps 第三列要粘回 tinyactor.deps 的标准形态是
        # https，ssh 形态就地换算）。
        URL=$(git -C "$REPO" remote get-url origin)
        case "$URL" in
            git@github.com:*) URL="https://github.com/${URL#git@github.com:}" ;;
        esac
        echo "deps 钉法: tinyactor  git+$URL  $FULLSHA"
        ;;
    *)
        echo "install.sh: WARNING 安装根自检不符: $GOT（期望 tavm $SHORT ...）" >&2
        echo "install.sh:   若 $GOT 里的 sha 是旧值，是上游 stamp 过期 bug：对象文件" >&2
        echo "install.sh:   未随 commit 重建。本脚本用全新 worktree 构建，不应出现；" >&2
        echo "install.sh:   出现请报告。" >&2
        exit 1
        ;;
esac
