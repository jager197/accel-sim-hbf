# HBF-Sim 快速仿真器使用说明（`hbf-fast-sim` v0.8.0）

`hbf-fast-sim` 是直接架在事件驱动内核 `libhbf` 与异构内存模块 `HeteroMemMgr` 之上的**独立快速仿真器**。

它专门用来解决微架构级 `accel-sim.out`（GPGPU-Sim 逐周期仿真）在做系统级实验时的两个痛点：
1. **速度快、编译零门槛**：纯 C++17 单二进制，无需编译完整 GPGPU-Sim 或依赖 `nvcc`，3 秒编完；单组大模型服务或十万条访存轨迹回放在 0.1~1.5 秒内跑完。
2. **不用重新抓 SASS Trace 就能直接测上层策略**：修改数据布局（权重切分、KV 摆放）、预取策略（跨层预取、Base-Die 暂存）、HBM–HBF 异构范式或封装形态时，不需要去改 vLLM/CUDA 源码重抓指令级 SASS trace，直接通过命令行参数或轻量 CSV 输入即可对比端到端 TTFT、TPOT、吞吐、通道偏斜与读放大。

> 原有的 `accel-sim.out` 微架构模式完全保留：可以用 `hbf-fast-sim` 快速扫几百组系统级配置，再用 `accel-sim.out` 跑单算子微架构校准。

---

## 1. 一键编译与自检

在仓库根目录下直接运行：

```bash
make build-fast
```

编译产物位于 `build/hbf-fast-sim`。查看内置的模型和 GPU 规格目录：

```bash
./build/hbf-fast-sim --list-models
./build/hbf-fast-sim --help
```

内置支持 **10 个主流大模型**（5 个 Dense：`qwen3-1.7b`、`llama3-8b`、`qwen2.5-32b`、`llama3-70b`、`llama3.1-405b`；5 个 MoE：`qwen3-30b-a3b`、`minimax-m2.5-230b`、`qwen3-235b-a22b`、`qwen3.5-397b`、`deepseek-v3-671b`）以及 **6 款 GPU 预设**（`v100`、`rtx4090`、`a100`、`h100`、`h200`、`b200`）。

---

## 2. 一键跑通三套标准对比实验

我们准备了开箱即用的批量扫描脚本 `util/fast_sim/run_demo_sweeps.py`，覆盖常见的三组论文级实验（异构范式与封装对比、数据布局与热专家常驻对比、预取与 Base-Die 暂存缓冲对比）：

```bash
python3 util/fast_sim/run_demo_sweeps.py --suite all
```

也可以单独跑某一组：

```bash
python3 util/fast_sim/run_demo_sweeps.py --suite paradigms   # 范式 + 并排/级联对比
python3 util/fast_sim/run_demo_sweeps.py --suite layouts     # MoE/KV 数据布局对比
python3 util/fast_sim/run_demo_sweeps.py --suite prefetch    # HBFetch / SlipStream / H3 预取对比
```

结果表格会直接打印到终端，同时把完整指标保存到 `artifact_runs/fast_sim_demo/*.csv`。

---

## 3. 模式一：大模型推理服务仿真（`llm-serve`）

内部实现了类 vLLM 的 Continuous Batching 连续批处理、Chunked Prefill 分块预填充、4 KiB Paged KV 分配和逐层计算–访存重叠执行。

### 3.1 数据布局实验（`--layout` 与 `--pin-hot-experts`）

支持 6 种物理地址布局策略：
- `page_stripe`（默认）：所有 4 KiB 页在全部 HBF 通道间轮转条带化。
- `channel_partition`：按连续分区绑定到单个通道（OCP §13.3.3 分区模式）。
- `expert_striped`：每个 MoE 专家内部按 4 KiB 条带打散到所有 HBF 通道，打满并发带宽。
- `expert_channel_bound`：单个 MoE 专家整体放在同一个通道内，多个激活专家撞车到同通道时会暴露明显的通道负载不均（`ChImbalance`）与排队尾延迟。
- `kv_layer_major`：按 `(序列, 层)` 连续组织 4 KiB Paged KV 块（推荐布局，读放大接近 `1.0x`）。
- `kv_token_interleaved`：按生成时间把所有层的 KV 交错追加到同一日志里，单层 Attention 读取历史 KV 时会跨大量 4 KiB 页产生严重的子页读放大（`KVReadAmp`）。

示例命令：

```bash
# 对比 MoE 专家跨通道条带化 vs 单专家绑单通道
./build/hbf-fast-sim llm-serve --model qwen3-235b-a22b --gpu h200 \
  --layout expert_striped --csv-out /tmp/layout_cmp.csv --tag striped

./build/hbf-fast-sim llm-serve --model qwen3-235b-a22b --gpu h200 \
  --layout expert_channel_bound --csv-out /tmp/layout_cmp.csv --tag bound

# 对比前 20% 热门专家常驻 HBM
./build/hbf-fast-sim llm-serve --model qwen3-235b-a22b --gpu h200 \
  --layout expert_striped --pin-hot-experts 0.20 --csv-out /tmp/layout_cmp.csv --tag pin20
```

### 3.2 预取与暂存策略实验（`--prefetch`）

支持 5 种预取策略：
- `none`：不预取，按需读取。
- `layer_lookahead`：计算第 `L` 层时异步预取 `L+1..L+k` 层权重/预测专家（配合 `--paradigm async-prefetch`）。
  - `--sw-launch-us 0` 对应 GPU 端零 CPU 介入下发（如 HBFetch CopyList）；
  - `--sw-launch-us 25` 对应传统 CPU 驱动 DMA 的唤醒开销；
  - `--pred-acc 0.85` 可调节跨层 MoE 路由预测准确率。
- `paced_staging`：对应 SlipStream 的 Base-Die SRAM 按需节流暂存（读完即释放槽位，不会提前冲刷未消费页，配合 `--staging-mb 16` 或 `40`）。
- `unpaced_stream`：对应无节流顺序流式预取（如 H3），在小容量暂存缓冲（如 16 MB）下会出现未消费页被提前挤出（`stageEvict`）和二次重取。
- `prefix_kv_prefetch`：多轮对话/共享系统提示词场景下，请求入队时提前异步拉取共享前缀 KV 块。

示例命令：

```bash
# GPU 端跨层预取（0 us 启动开销）
./build/hbf-fast-sim llm-serve --model qwen3.5-397b --gpu h200 \
  --paradigm async-prefetch --prefetch layer_lookahead --lookahead 1 --sw-launch-us 0

# SlipStream 40MB Base-Die SRAM 节流暂存 vs H3 16MB 无节流流式预取
./build/hbf-fast-sim llm-serve --model qwen3.5-397b --gpu h200 \
  --prefetch paced_staging --staging-mb 40

./build/hbf-fast-sim llm-serve --model qwen3.5-397b --gpu h200 \
  --prefetch unpaced_stream --staging-mb 16
```

### 3.3 四种异构访问范式与两种封装拓扑（`--paradigm` / `--topology`）

- `--paradigm`：
  - `flat`：扁平独立编址，权重/KV 静态划分在 HBM 或 HBF（配合 `--kv-in-hbf 0|1`、`--dense-in-hbf 0|1`）。
  - `paging`：HBM 作为 HBF 的虚拟内存分页缓存（支持 `--page-size-kb 4|64`、`--fault-us` 缺页异常处理延迟、`--tlb-us` TLB 击落开销、脏页换出写回）。
  - `async-prefetch`：软件/GPU 显式异步预取搬运到 HBM。
  - `base-die-staging`：片外 Base-Die SRAM 暂存缓冲模式。
- `--topology`：
  - `beside`（并排直连）：HBM 与 HBF 各自独立连到 GPU，互不抢链路。
  - `cascaded`（级联扩展）：HBF 挂在 HBM Base Die 后面，省 GPU 引脚、可扩更多堆栈（如 `--hbm-stacks 6 --hbf-stacks 6`），但共用中继通道并多一跳延迟。

### 3.4 喂入真实的请求轨迹与 MoE 路由轨迹

不需要用内置合成负载时，可以直接传 CSV：
- `--request-trace util/fast_sim/sample_traces/sharegpt_multi_turn.csv`
  格式：`req_id,arrival_ms,prompt_tokens,output_tokens,shared_prefix_tokens,prefix_group_id`
- `--router-trace util/fast_sim/sample_traces/qwen3_moe_router_sample.csv`
  格式：`step,layer,experts`（激活专家编号用分号 `;` 分隔，例如 `0;1;4;12;19;33`）

---

## 4. 模式二：访存轨迹直接高速回放（`trace-replay`）

如果你手里已经有现成的访存序列，或者想把仓库里的 `.traceg` / `.traceg.xz`（NVBit 抓出来的真实 GPU SASS 指令轨迹）直接拿来做 HBF 数据布局与预取实验，分两步即可：

### 第一步（可选）：从 `.traceg` / `.traceg.xz` 提取全局访存 CSV

`util/fast_sim/extract_traceg_mem.py` 会自动解析 SASS 指令里的活跃线程掩码（active mask）与三种地址压缩格式，按 Warp 合并成缓存行粒度的全局读写请求，还支持可选的 `--l2-cache-mb` 模拟片上 L2 Cache 过滤：

```bash
# 从随附的 Qwen3 解码内核 .traceg.xz 提取访存轨迹（带 4 MiB L2 过滤）
python3 util/fast_sim/extract_traceg_mem.py \
  --input experiments/21_llm_inference/results/20260914-decode \
  --output /tmp/qwen_decode_mem.csv \
  --max-kernels 16 --max-ops 50000 --l2-cache-mb 4
```

也可以自己生成任意 CSV，只要包含表头 `timestamp_ns,op,addr,bytes,region`（例如 `100.0,READ,0x1000,4096,expert`），或者直接喂之前 `accel-sim.out` 产出的 `hbf.csv` 生命周期轨迹。

### 第二步：用 `hbf-fast-sim trace-replay` 秒级回放

```bash
# 对比条带化布局 vs 通道分区布局
./build/hbf-fast-sim trace-replay --trace /tmp/qwen_decode_mem.csv --layout page_stripe
./build/hbf-fast-sim trace-replay --trace /tmp/qwen_decode_mem.csv --layout channel_partition

# 开启滑动窗口预取或 SlipStream 暂存回放
./build/hbf-fast-sim trace-replay --trace /tmp/qwen_decode_mem.csv \
  --prefetch paced_staging --staging-mb 16 --trace-pf-window 128
```

---

## 5. 真机 GPU 稀疏锚点校准与跨保真度验证

除了内置默认参数，还支持加载真机 GPU 稀疏锚点校准文件（`--op-profile`），将全 HBM 基线的 TTFT / TPOT 误差压到 4%–7% 以内：

```bash
# 直接使用随附的 RTX 4090 Qwen3-8B 校准参数文件
./build/hbf-fast-sim llm-serve --model qwen3-8b --gpu rtx4090 \
  --op-profile util/fast_sim/profiles/rtx4090_qwen3_8b.csv \
  --dense-in-hbf 0 --kv-in-hbf 0 --num-reqs 4 --prompt-len 1024 --output-len 13

# 如需在新显卡或新模型上重新采集锚点并做留出法验证：
python3 util/fast_sim/calibrate_gpu.py \
  --model-path <本地HF模型目录> --model-name qwen3-8b --gpu-preset rtx4090 \
  --profile-out util/fast_sim/profiles/my_gpu.csv --results-csv /tmp/cal_eval.csv

# 跨保真度交叉验证（对比周期级 accel-sim.out 与 hbf-fast-sim）：
python3 util/fast_sim/validate_cross_fidelity.py --out-csv /tmp/cross_fidelity.csv
```

---

## 6. 二次开发：去哪里改自己的新布局或新预取算法？

代码全部是清晰的纯头文件模块化结构，改完后执行 `make build-fast`（约 2~3 秒）即可生效：
- **新增物理地址映射 / 数据摆放策略**：直接看 `hbf/hbf_layout.h` 里的 `LayoutMapper`（不到 300 行）。
- **新增预取器或调度策略**：直接看 `hbf/hbf_llm_serving.h` 里的 `LlmServingEngine::run()`（层间预取下发逻辑）和 `run_memory_trace_replay()`。
- **修改 HBM–HBF 页表/暂存缓冲/级联中继硬件细节**：看 `hbf/hbf_hetero.h` 里的 `HeteroMemMgr`。
- **修改底层 NAND Plane / Program Suspend / UCIe / LDPC / 温度节流物理状态机**：看 `hbf/libhbf.h` 里的 `HbfDevice`。
