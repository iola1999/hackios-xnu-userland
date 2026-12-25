# sapd：本机 FairPlay SAP 签名服务

`sapd` 在设备本机为 Apple Media Services（AMS）请求生成 FairPlay SAP（Mescal）签名，即 `X-Apple-ActionSignature` 所需的签名数据。设备上的硬件 FairPlay 不可用，`sapd` 用 Unicorn 模拟运行 Apple 的 macOS x86 版 `CoreFP`，与 Apple 公开端点完成 SAP 握手后对请求数据签名。

签名引擎是 [ipatool v2.7.0](https://github.com/majd/ipatool/tree/v2.7.0) 的 `internal/sap`。服务结构参考 HakiOS `tools/sapd`（见顶层[上游对照 §2](https://github.com/iola1999/hackios-redmi-k90-annibale/blob/main/docs/analysis/2026-12-01-upstream-review.md#2-hakios-toolssapd-的用途与实现)），本目录文件为本仓自行编写。

## 1. 接口

- 默认监听 `127.0.0.1:8099`。`POST /sign` 的请求体为待签原始字节（1 B～1 MiB），成功时返回 200 和原始签名（`application/octet-stream`）。
- 空请求体返回 400。SAP 会话无法建立时返回 503，响应正文为错误原文。
- 启动后先监听端口，再在后台建立 SAP 会话。网络未就绪时从 5 s 开始重试，间隔逐次加倍，最长 60 s。会话建立期间到达的请求会等待建立结束。
- 签名出错时关闭当前会话，重建一次后再签。
- 本机回环地址暂不可用时，每秒重试监听。

命令行参数：

| 参数 | 默认值 | 说明 |
|---|---|---|
| `-listen` | `127.0.0.1:8099` | 监听地址 |
| `-home` | 可执行文件旁的 `sapd-home`（存在时） | 设为 `HOME`，不存在时自动创建；ipatool 在其下的 `Library/Caches/ipatool` 读写缓存 |
| `-hwid` | `020000000001` | SAP 硬件标识，十六进制，1～20 字节；默认值为本地管理型合成地址 |
| `-prefetch` | 关 | 下载并校验 Apple 资产后退出，供 `build.sh` 使用 |

## 2. 构建

在 macOS 宿主上运行：

```sh
userland/src/sapd/build.sh --no-assets OUT_DIR          # 仅编 iOS arm64 sapd（根盘与 Release 打包默认入口）
userland/src/sapd/build.sh OUT_DIR                      # iOS arm64 sapd 并预拉取 sapd-home
userland/src/sapd/build.sh --host OUT_DIR               # macOS，供宿主验证
userland/src/sapd/build.sh --source-archive FILE.tar.gz # 打包 sapd + ipatool + Unicorn 对应源码包
```

宿主依赖：Go（ipatool 模块要求 1.25 及以上；脚本默认通过 `GOTOOLCHAIN` 使用 go1.25.5）、带 iPhoneOS SDK 的 Xcode；iOS 构建另需 `cmake` 与 `ninja`。

构建步骤：

1. 从 Go 模块缓存取出 ipatool v2.7.0（经 `go.sum` 校验），复制到临时目录，把 `main.go` 放进 `cmd/sapd`。`internal/` 包只能在 ipatool 模块内部导入，所以采用这种方式。
2. 编译宿主版 `sapd`，用 `-prefetch` 把 4 个 Apple 资产准备到 `OUT_DIR/sapd-home`。`--host` 模式到此结束，宿主版即为产物。
3. iOS 模式下载 Unicorn 2.1.4 源码包（SHA-256 固定），打上 ipatool 的 `tools/patches/unicorn-ios.patch`，用 cmake 与 ninja 编出只含 x86 目标的静态库。
4. 以 `CGO_ENABLED=1 GOOS=ios GOARCH=arm64` 交叉编译，`-force_load` 链入 Unicorn 并导出其符号（ipatool 通过 `dlsym(RTLD_DEFAULT)` 查找 Unicorn 接口），最后按 `sapd.entitlements` 做 ad hoc 签名。

环境变量：

- `SAPD_ASSETS`：已有资产目录，构建时复制而不重新下载；默认取宿主 `~/Library/Caches/ipatool/sap/apple-assets-v2`（存在时）。
- `UNICORN_TARBALL`：本地 Unicorn 2.1.4 源码包，同样校验 SHA-256。
- `IOS_MIN`：iOS 部署目标，默认 `15.0`。
- `JOBS`：Unicorn 并行编译数。
- `TMPDIR`：临时目录的上级位置；脚本退出时删除自建的临时目录。
- `GOTOOLCHAIN`：Go 工具链，默认 `go1.25.5`。Go 1.26 的 arm64 运行时在自旋等待中读取 `CNTFRQ_EL0` 与 `CNTVCT_EL0`（`runtime.procyieldAsm`），K90 内核在 EL0 拦截这两个寄存器，2026-12-08 用 Go 1.26 构建的 `sapd` 在设备上因 `SIGILL` 退出。Go 1.25 的自旋只用 `YIELD`。

## 3. 运行布局

```text
OUT_DIR/sapd
OUT_DIR/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CommerceKit
OUT_DIR/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CommerceCore
OUT_DIR/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CoreFP
OUT_DIR/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/CoreFP.icxs
```

- 4 个资产合计约 38 MB，来自 Apple 软件更新包 `OSXUpd10.9.pkg`。ipatool 每次加载时校验文件大小与 SHA-256，校验通过时只读不写，因此可以放在只读系统卷。
- `sapd` 与 `sapd-home` 需放在同一目录，或用 `-home` 指定资产目录的上级。运行 `sapd` 的用户须能读取这些文件。
- iOS 版静态链接 Unicorn。宿主版首次运行时由 ipatool 从 PyPI 下载 Unicorn 动态库（ipatool 固定其 SHA-256），缓存到同一 `HOME` 下。
- 翻译缓存是 1 GiB 的匿名读写映射，执行前用 `mprotect` 切换为可读可执行，不使用 `MAP_JIT`。运行环境需允许匿名页改为可执行并执行未签名页面。
- SAP 握手访问 `s.mzstatic.com` 与 `fpinit.itunes.apple.com`。TLS 证书校验使用系统 Security 框架，域名解析使用系统解析器。

## 4. 许可与分发边界

- ipatool 使用 MIT 许可（[`LICENSE.ipatool.txt`](LICENSE.ipatool.txt)）。
- Unicorn 使用 GPL-2.0 许可（[`LICENSE.unicorn.GPL-2.0.txt`](LICENSE.unicorn.GPL-2.0.txt)），iOS 版 `sapd` 静态链接 Unicorn。可执行文件只在本地或发版时构建，不提交到 Git 仓库。
- `userland/build.sh`（`FLASHBOOT=1`）默认调用 `build.sh --no-assets` 将 `sapd` 装入启动卷 `flashboot.apfs` 的 `/bin/sapd`（运行期挂载在 `/private/preboot/bin/sapd`，避开内核后方 128 MiB 内的 `root.apfs` 窗口上限）；`tools/k90auto/package.py` 默认（`MESCAL=1`）核对启动卷中的 `/bin/sapd` 并以 `-home /private/var/annibale-sapd/sapd-home` 开机后台自启。`sapd` 作为独立进程仅经 `127.0.0.1:8099` HTTP 套接字通信。`tools/release/build-release.py` 发版时随包附带上述两份许可证，并同步生成完整对应源码包 `hackios-k90-vX.Y.Z-sapd-src.tar.gz`。
- Apple 资产不提交到 Git 仓库，也不打入根盘或 Release 压缩包；设备上首次连网启动时由 `sapd`（`ipatool` `internal/sap/assets`）按固定偏移与 SHA-256 从 Apple 官方更新服务器拉取并持久化缓存至 `/private/var/annibale-sapd/sapd-home`。
