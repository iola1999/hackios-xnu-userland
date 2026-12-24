# ir3 输出优化回归测试

## 1. 运行

`test-ir3-output-contracts.py` 从固定 SHA-256 的 Mesa 26.2.5 发布包解压源码，在新目录构建原生 `libfreedreno_ir3`、NIR 与测试程序。它先运行旧版，再应用 `0018-ir3-alias-relative-and-fsat.patch` 和 `0035-ir3-skip-unassigned-outputs.patch`，重新编译同一测试。测试不访问 GPU。

依赖为 Python 3.12 或更新版本、Mako、PyYAML、packaging、Meson 1.12.1、C/C++ 编译器、Ninja、Bison 3.8、Flex、pkg-config 与 patch。macOS 自带的 Bison 版本过旧；使用 Homebrew Bison，并将其目录放在 `PATH` 前面。构建使用 `--wrap-mode=nofallback`，缺少依赖会直接报告，不下载 Meson 子项目。

从用户态仓库根目录执行，`out/ir3-output-contracts` 必须尚不存在：

```sh
python3 -m venv out/ir3-test-venv
out/ir3-test-venv/bin/pip install mako pyyaml packaging meson==1.12.1
PATH="$(brew --prefix bison)/bin:$PATH" CC=clang CXX=clang++ \
  out/ir3-test-venv/bin/python tools/mesa/tests/test-ir3-output-contracts.py \
  --archive ../hackios-xnu-kernel/xnu-deps/build/mesa/mesa-26.2.5.tar.xz \
  --work-dir out/ir3-output-contracts --jobs 4
```

脚本仅在新目录中追加测试目标，不修改 `mk-mesa.sh` 使用的源码或构建目录。`baseline.log` 和 `fixed.log` 包含每项检查及生成的 A830 指令。构建输出保存在 `setup.log`、`baseline-build.log`、`fixed-build.log` 和各补丁的 `*.patch.log`。旧版必须复现位置输出丢失，修复版必须通过全部检查。

## 2. 样本与检查

`ir3-output-contracts.c` 通过 `ir3_shader_get_variant()` 编译同一顶点着色器的绘制和分箱版本，检查各自的位置寄存器及插值输出。片元测试检查纯色输出查找，另直接调用 `ir3_create_alias_rt()`，并通过 NIR finalize、`ir3_compile_shader_nir()` 与 ISA assembler 检查输出掩码、SSA 引用、寄存器、指令类型和饱和标记。

| 样本 | 旧版 26.2.5 | 应用补丁后 |
| --- | --- | --- |
| 纹理坐标在位置之前 | 绘制版本正常，分箱查到 `INVALID_REG` | 分箱读到有效位置寄存器，纹理坐标已移除 |
| 位置在纹理坐标之前 | 两个版本都读到有效位置寄存器 | 相同行为 |
| 纯色片元输出 | 四个分量均由 `alias.rt` 写入，无通用寄存器，仍可查到输出 | 相同行为 |
| 相对常量 MOV 输出，偏移 12、地址值 4 | 生成 alias.rt，移除原输出，检查失败 | 无 alias.rt，原 SSA 输出、偏移和地址保留 |
| 绝对常量 c3.x 输出 | 生成 alias.rt，源寄存器保留 | 相同行为 |
| 立即数 0.5 输出 | 生成 alias.rt，值保留 | 相同行为 |
| `fsat(bitcast<float>(ixor(input.x, input.y)))`，单次使用 | `xor.b (sat)`，检查失败 | `xor.b` 后保留 `max.f (sat)` |
| `fsat(bitcast<float>(iadd(input.x, input.y)))`，单次使用 | `add.u (sat)`，检查失败 | `add.u` 后保留 `max.f (sat)` |
| XOR 结果另写一个输出，再执行 fsat | 保留 `max.f (sat)` | 相同行为 |
| 浮点加法后执行 fsat | `add.f (sat)` | 相同行为 |

2026-11-12 的 macOS arm64 原生运行包含 16 项检查：旧版 3 项失败，修复版 16 项通过。四个 NIR 样本均成功编译和汇编。生产准备树中的 `ir3_alias.c`、`instr-a3xx.h` 与发布包逐字节相同，补丁也通过该准备树上的 `patch --dry-run`。

## 3. 验证范围

宿主测试验证优化器的数据保留和 A830 指令选择，包含 ISA 汇编。它使用发布包加本补丁。另一次隔离构建从相同发布包应用本仓库全部 Mesa 补丁，并复制 AIR 与 annibale-drm 源码，已完成 `libannibaleair.dylib` 的 arm64e 链接，目标最低版本 iOS 26.0，SDK 27.1。实际 GPU 像素仍待真机验证。

`tools/air/check.sh -q` 已执行，因缺少 `build/mesa-host/build/src/compiler/air/air2nir` 提前退出，未进入 AIR corpus 测试。四个输入 metallib 均存在。该入口的宿主构建脚本仍固定 Mesa 25.0.7，本轮未调用它。

后续真机 fsat 样本可用运行时整数输入产生 `uintBitsToFloat(bits ^ mask)`，覆盖 -0.5、0.5、1.5，预期输出分别为 0、0.5、1。目标使用浮点附件，防止 UNORM 写回的截断影响判断。相对常量样本需确认最终 ir3 含相对常量 MOV，并用不同数组元素及非零索引核对输出；普通 UBO 读取可能被编译成其他指令，无法覆盖本次 alias.rt 分支。

补丁移植自上游 [8511f446](https://gitlab.freedesktop.org/mesa/mesa/-/commit/8511f446715cc79ccd72bbd1c26471135d774dea) 与 [5a9db0be](https://gitlab.freedesktop.org/mesa/mesa/-/commit/5a9db0be64e090164930593c6cd13d08ad45123f)。`is_sat_compatible()` 移到两个浮点类别判断函数之后，满足 26.2.5 的声明顺序；条件与上游修复保持一致。

## 4. ir3 `uclz` 回归

`test-ir3-uclz.py` 使用同一份 Mesa 26.2.5 发布包单独构建 `ir3-uclz.c`。脚本先运行未补丁版本，要求复现 `Unhandled ALU op: uclz` 中止；再应用 `0037-ir3-uclz.patch`，分别编译 varying 输入和 uniform 输入的两份最小片段着色器。修复版必须编译成功、完成 A830 ISA 汇编，并在 ir3 中保留 `CLZ_B`、`SEL_B32` 和立即数 32 的零输入处理。

运行方式与第 1 节相同，只替换脚本和工作目录：

```sh
PATH="$(brew --prefix bison)/bin:$PATH" CC=clang CXX=clang++ \
  out/ir3-test-venv/bin/python tools/mesa/tests/test-ir3-uclz.py \
  --archive ../hackios-xnu-kernel/xnu-deps/build/mesa/mesa-26.2.5.tar.xz \
  --work-dir out/ir3-uclz --jobs 4
```

该测试不访问 GPU。它验证编译不再中止以及指令选择形状；`CLZ_B` 对输入 0 的硬件结果仍需真机数值探针复核。

## 5. ir3 与 A830 补丁栈回归（`0041`～`0049`）

`test-ir3-a830-fixes.py` 从经 SHA-256 校验的 Mesa 26.2.5 发布包出发，先以 `--fuzz=0` 应用全量既有 K90 补丁栈（`tools/mesa/*.patch` 与 `rebase-26/0000*`～`0040*`）并构建 `ir3-a830-fixes.c` 与 `fd6-a830-fixes.cc`，验证 11 项基线缺陷全部复现；再以 `--fuzz=0` 依次应用 `0041`～`0049`，编译检查 `libfreedreno.a`、`tu_shader.cc.o`、`tu_pipeline.cc.o` 及两个测试程序，并验证全部 12 项修复检查通过。

运行方式与第 1 节相同：

```sh
PATH="$(brew --prefix bison)/bin:$PATH" CC=clang CXX=clang++ \
  out/ir3-test-venv/bin/python tools/mesa/tests/test-ir3-a830-fixes.py \
  --archive ../hackios-xnu-kernel/xnu-deps/build/mesa/mesa-26.2.5.tar.xz \
  --work-dir out/ir3-a830-fixes --jobs 4
```

该测试在宿主机离线运行，覆盖范围包括特殊寄存器 `(last)` 过滤、编译失败返回错误（未处理 intrinsic、死循环、工作组波数超限与可变工作组放行）、计算着色器 `samgq` 拆分为 `samgp0-3`、64 位常量基址大偏移、禁止 `nir_opt_if` 还原 64 位 phi、`getfiberid` lane 读取、循环出口 `(jp)` 保留、A830 `PC_DGEN_RAST_CNTL` 寄存器编码以及大 BO 内非 4 行对齐线性导入的 `sysmem_only` 判定。实际 GPU 硬件执行结果待设备上线后在真机轮次复核。
