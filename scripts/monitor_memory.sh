#!/bin/bash
# ============================================================================
# ti_features 内存监控脚本
#
# 基于日志事件精确追踪每级别存活流数，计算内存占用。
# 用法:
#   ./monitor_memory.sh [log_file] [record_file]
#   watch -n 3 ./monitor_memory.sh [log_file] [record_file]
#
# 日志事件语义:
#   "created, level=0"         → TINY  +1
#   "upgraded to level 1"      → TINY  -1, SMALL  +1
#   "upgraded to level 2"      → SMALL -1, MEDIUM +1
#   "upgraded to level 3"      → MEDIUM-1, LARGE +1
#   "destroyed, level=0"         → TINY  -1
#   "destroyed, level=1"         → SMALL -1
#   "destroyed, level=2"         → MEDIUM-1
#   "destroyed, level=3"         → LARGE -1
# ============================================================================

LOG="${1:-/data/mesasoft/sapp_run/log/__featlog_ti_features_log.2026-07-31}"
RECORD="${2:-memory_monitor_record.csv}"

# ============================================================================
# 内存常量（字节）
# 来源: src/utils/memory_pool.h -> flow_mem_pool_calc_size_ex()
# ============================================================================
# 级别        seq_len   动态数组      窗口     Burst   响应延迟   环形Buffer   Temp    对齐后总计
# TINY        64        2,048         1,200   1,536    8,000      4,416       8,192    25,408
# SMALL       256       8,192         1,200   6,144    8,000      17,664      8,192    49,408
# MEDIUM      1,000     32,000        1,200   24,000   8,000      69,000      8,192   142,400
# LARGE       5,000     160,000       1,200   120,000  8,000      345,000     8,192   642,432
# ============================================================================

# 内存池精确大小（来自 flow_mem_pool_calc_size_ex，64字节对齐）
TINY_POOL=25408
SMALL_POOL=49408
MEDIUM_POOL=142400
LARGE_POOL=642432

# 每流额外开销（flow_feature_state_t + first_n_lens + flow_mem_pool_t + 分配器开销）
# 此为估算值，实际值取决于编译器对齐，约 3.2~3.5 KB
OVERHEAD_PER_FLOW=3500

# ============================================================================
# 单次 awk 扫描完成全部 8 种事件计数（替代 8 次 grep -c）
# ============================================================================

read CREATED UPG_TO_1 UPG_TO_2 UPG_TO_3 CLOSE_L0 CLOSE_L1 CLOSE_L2 CLOSE_L3 <<EOF
$(awk '
    /created, level=0/       { c0++ }
    /upgraded to level 1/    { u1++ }
    /upgraded to level 2/    { u2++ }
    /upgraded to level 3/    { u3++ }
    /destroyed, level=0/       { x0++ }
    /destroyed, level=1/       { x1++ }
    /destroyed, level=2/       { x2++ }
    /destroyed, level=3/       { x3++ }
    END {
        printf "%d %d %d %d %d %d %d %d\n", c0+0, u1+0, u2+0, u3+0, x0+0, x1+0, x2+0, x3+0
    }
' "$LOG" 2>/dev/null
)
EOF

# ============================================================================
# 计算当前存活流数（事件守恒）
# ============================================================================

# TINY  = 创建 - 升级到L1 - 在L0关闭
TINY=$(( CREATED - UPG_TO_1 - CLOSE_L0 ))
# SMALL = 升级到L1 - 升级到L2 - 在L1关闭
SMALL=$(( UPG_TO_1 - UPG_TO_2 - CLOSE_L1 ))
# MEDIUM= 升级到L2 - 升级到L3 - 在L2关闭
MEDIUM=$(( UPG_TO_2 - UPG_TO_3 - CLOSE_L2 ))
# LARGE = 升级到L3 - 在L3关闭
LARGE=$(( UPG_TO_3 - CLOSE_L3 ))

# 容错：防止负数
TINY=$(( TINY > 0 ? TINY : 0 ))
SMALL=$(( SMALL > 0 ? SMALL : 0 ))
MEDIUM=$(( MEDIUM > 0 ? MEDIUM : 0 ))
LARGE=$(( LARGE > 0 ? LARGE : 0 ))

# ============================================================================
# 计算内存占用
# ============================================================================

# 各层内存池总大小（字节）
MEM_TINY=$(( TINY * TINY_POOL ))
MEM_SMALL=$(( SMALL * SMALL_POOL ))
MEM_MEDIUM=$(( MEDIUM * MEDIUM_POOL ))
MEM_LARGE=$(( LARGE * LARGE_POOL ))

# 总流数
TOTAL_FLOWS=$(( TINY + SMALL + MEDIUM + LARGE ))

# 总内存池占用
TOTAL_POOL_MEM=$(( MEM_TINY + MEM_SMALL + MEM_MEDIUM + MEM_LARGE ))

# 加上每流结构体开销
TOTAL_OVERHEAD=$(( TOTAL_FLOWS * OVERHEAD_PER_FLOW ))
TOTAL_MEM=$(( TOTAL_POOL_MEM + TOTAL_OVERHEAD ))

# ============================================================================
# 获取 sapp 进程实际内存 (RES)
# ============================================================================

SAPP_PID=""
SAPP_RES_RAW=""
SAPP_RES_MB=""
SAPP_CPU=""
SAPP_MEM_PCT=""

SAPP_LINE=$(top -b -n 1 -c 2>/dev/null | awk '/[s]app/{print $1,$6,$9,$10; exit}')
if [ -n "$SAPP_LINE" ]; then
    SAPP_PID=$(echo "$SAPP_LINE" | awk '{print $1}')
    SAPP_RES_RAW=$(echo "$SAPP_LINE" | awk '{print $2}')
    SAPP_CPU=$(echo "$SAPP_LINE" | awk '{print $3}')
    SAPP_MEM_PCT=$(echo "$SAPP_LINE" | awk '{print $4}')

    # 解析 RES 值为 MB（top 输出带后缀: 无=KB, m=MB, g=GB, t=TB）
    case "${SAPP_RES_RAW##*[0-9.]}" in
        g|G) SAPP_RES_MB=$(echo "scale=1; ${SAPP_RES_RAW%[gG]} * 1024" | bc) ;;
        m|M) SAPP_RES_MB=$(echo "scale=1; ${SAPP_RES_RAW%[mM]} * 1" | bc) ;;
        t|T) SAPP_RES_MB=$(echo "scale=1; ${SAPP_RES_RAW%[tT]} * 1048576" | bc) ;;
        *)   SAPP_RES_MB=$(echo "scale=1; ${SAPP_RES_RAW} / 1024" | bc) ;;
    esac
fi

# ============================================================================
# 格式化输出
# ============================================================================

NOW=$(date '+%Y-%m-%d %H:%M:%S')
TINY_POOL_KB=$(echo "scale=1; $TINY_POOL/1024" | bc)
SMALL_POOL_KB=$(echo "scale=1; $SMALL_POOL/1024" | bc)
MEDIUM_POOL_KB=$(echo "scale=1; $MEDIUM_POOL/1024" | bc)
LARGE_POOL_KB=$(echo "scale=1; $LARGE_POOL/1024" | bc)
POOL_MEM_MB=$(echo "scale=2; $TOTAL_POOL_MEM/1024/1024" | bc)
OVERHEAD_MB=$(echo "scale=2; $TOTAL_OVERHEAD/1024/1024" | bc)
TOTAL_MEM_MB=$(echo "scale=2; $TOTAL_MEM/1024/1024" | bc)
TOTAL_MEM_GB=$(echo "scale=2; $TOTAL_MEM/1024/1024/1024" | bc)
SAPP_RES_GB=$(echo "scale=2; $SAPP_RES_MB/1024" | bc)

cat <<REPORT
==========================================
  ti_features 内存监控  [$NOW]
==========================================
  [事件累计]
  created             : $CREATED
  upgraded to level 1 : $UPG_TO_1
  upgraded to level 2 : $UPG_TO_2
  upgraded to level 3 : $UPG_TO_3
  destroyed (level=0)   : $CLOSE_L0
  destroyed (level=1)   : $CLOSE_L1
  destroyed (level=2)   : $CLOSE_L2
  destroyed (level=3)   : $CLOSE_L3
------------------------------------------
  [当前存活流数]
  TINY  (seq=64)   : ${TINY}  (pool: ${TINY_POOL_KB} KB/流)
  SMALL (seq=256)  : ${SMALL}  (pool: ${SMALL_POOL_KB} KB/流)
  MEDIUM(seq=1000) : ${MEDIUM}  (pool: ${MEDIUM_POOL_KB} KB/流)
  LARGE (seq=5000) : ${LARGE}  (pool: ${LARGE_POOL_KB} KB/流)
------------------------------------------
  总流数            : ${TOTAL_FLOWS}
------------------------------------------
  [日志推算内存]
  内存池合计        : ${POOL_MEM_MB} MB
  结构体开销(估)    : ${OVERHEAD_MB} MB
  推算总内存(估)    : ${TOTAL_MEM_MB} MB  (${TOTAL_MEM_GB} GB)
------------------------------------------
  [sapp 进程实际内存]
REPORT

if [ -n "$SAPP_PID" ]; then
    printf "  PID               : %s\n" "$SAPP_PID"
    printf "  RES               : %s\n" "$SAPP_RES_RAW"
    printf "  RES (MB)          : %s MB  (%s GB)\n" "$SAPP_RES_MB" "$SAPP_RES_GB"
    printf "  CPU               : %s%%\n" "$SAPP_CPU"
    printf "  MEM%%              : %s%%\n" "$SAPP_MEM_PCT"
else
    echo "  (未找到 sapp 进程)"
fi

echo "=========================================="

# ============================================================================
# 追加记录到文件
# ============================================================================

if [ ! -f "$RECORD" ]; then
    echo "timestamp,tiny,small,medium,large,total_flows,pool_mem_mb,overhead_mem_mb,est_total_mb,sapp_res_mb,sapp_cpu_pct,sapp_mem_pct" > "$RECORD"
fi

echo "${NOW},${TINY},${SMALL},${MEDIUM},${LARGE},${TOTAL_FLOWS},${POOL_MEM_MB},${OVERHEAD_MB},${TOTAL_MEM_MB},${SAPP_RES_MB},${SAPP_CPU},${SAPP_MEM_PCT}" >> "$RECORD"
