# Path Tracer · 基于 Vulkan 计算管线的 GPU 路径追踪渲染器

<p>
  <img alt="C++" src="https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus&logoColor=white">
  <img alt="Vulkan" src="https://img.shields.io/badge/Vulkan-1.0%20Core-A41E22?logo=vulkan&logoColor=white">
  <img alt="CMake" src="https://img.shields.io/badge/CMake-3.20%2B-064F8C?logo=cmake&logoColor=white">
  <img alt="GLSL" src="https://img.shields.io/badge/GLSL-compute-5586A4">
  <img alt="Platform" src="https://img.shields.io/badge/platform-Windows-lightgrey">
</p>

> 一个从零手写的 GPU 路径追踪渲染器：C++17 + GLSL。Vulkan 基础层（Instance / Device / Swapchain / Command / Sync）自己搭，场景以 storage buffer 存放并用手写 BVH 遍历，蒙特卡洛路径积分全部在 compute shader 里完成，多帧渐进累积收敛。

![cube](./images/cube.png)

## 项目定位

这是一个**从零实现的 GPU 路径追踪器**：不使用任何引擎、不使用 `VK_KHR_ray_tracing` 硬件光追扩展。Vulkan 基础层、CPU 端 BVH 构建、GLSL 端的求交与遍历、蒙特卡洛积分与多帧累积都由自己实现。

渲染目标不是「跑通一个三角形」，而是把离线渲染教材里的渲染方程，真正落到 GPU 的线程模型、缓冲区布局和同步屏障上；每一步都以「能编译、能上屏、能出图、能收敛」为标准迭代推进。

> **关于 Vulkan 版本**：代码通过 `VkApplicationInfo.apiVersion = VK_API_VERSION_1_0` 使用 Vulkan 1.0 核心 API，设备扩展只启用 `VK_KHR_swapchain`；构建环境使用 Vulkan 1.3 SDK（头文件、Validation Layer、`glslc`）。项目没有使用 dynamic rendering、synchronization2、timeline semaphore 等 1.2/1.3 新特性。

## 核心特性

- **计算着色器驱动的积分器**：`local_size 8×8` 工作组，一像素一线程，逐像素独立完成路径积分，结果写入 `rgba32f` storage image 后经 `vkCmdBlitImage` 呈现。
- **手写 BVH 加速结构**：CPU 端按质心包围盒最长轴中位数划分（`std::nth_element`）构建，三角形索引就地重排；GPU 端用显式栈迭代遍历，节点按 48 字节紧凑打包并用 `static_assert` 固化。
- **蒙特卡洛路径追踪**：余弦加权半球采样、直接光采样（阴影射线）、俄罗斯轮盘赌无偏截断、最多 5 次弹射。
- **渐进式累积**：对同一张 storage image 做滑动平均，噪声按 $1/\sqrt{n}$ 收敛；窗口缩放时重置累积。
- **工程化的 Vulkan 封装**：`RenderContextDeps / SwapchainDeps / CommandDeps / SyncDeps` 只读依赖结构体显式传递，各子系统只依赖自己需要的设备状态，不使用全局单例。
- **窗口生命周期**：处理交换链 `OUT_OF_DATE / SUBOPTIMAL`、最小化暂停；重建交换链时重建 storage image 并更新全部描述符集的 binding 0。

## 渲染原理：从渲染方程到一行 GLSL

### 渲染方程

对表面点 $x$、出射方向 $\omega_o$，忽略自发光项：

$$
L_o(x,\omega_o) = \int_{\Omega^+} f_r(x,\omega_i,\omega_o)\, L_i(x,\omega_i)\, (\omega_i \cdot n)\, \mathrm{d}\omega_i
$$

这个积分没有解析闭式解（$L_i$ 本身又依赖其他表面的积分），所以用蒙特卡洛方法构造一个**期望等于原积分的随机估计**。

### 蒙特卡洛估计与「权重为什么化简成反照率」

在半球 $\Omega^+$ 上按概率密度 $p(\omega_i)$ 采样 $N$ 条方向：

$$
\langle L_o \rangle = \frac{1}{N}\sum_{k=1}^{N} \frac{f_r(x,\omega_k,\omega_o)\,L_i(x,\omega_k)\,(\omega_k \cdot n)}{p(\omega_k)}
$$

本项目使用**余弦加权半球采样**，概率密度为：

$$
p(\omega) = \frac{\cos\theta}{\pi}
$$

对朗伯（Lambertian）材质，BRDF 为 $f_r = \rho/\pi$（$\rho$ 为反照率）。代入上式，$\cos\theta/\pi$ 与分母完全抵消：

$$
\frac{f_r \cdot (\omega_k\cdot n)}{p(\omega_k)} = \frac{(\rho/\pi)\cos\theta}{\cos\theta/\pi} = \rho
$$

这就是 `shader.comp` 里只有一句 `throughput *= albedo;`、看不到任何 $\cos$ 和 $\pi$ 的原因——**余弦采样把几何因子和归一化常数一起消掉了**。代码中的采样公式（Malley 方法）为：

```
cosTheta = sqrt(1 - u1),  sinTheta = sqrt(u1),  phi = 2π * u2
```

其中 $u_1,u_2$ 由 `pcg_hash` 从像素坐标与帧号派生，保证同一像素在不同帧上取到互不相关的序列。

### 直接光与阴影射线

每个弹射点先向点光源发一条**阴影射线**做可见性测试（起点沿法线偏移 `1e-4` 防自相交），未被遮挡则累加：

```
radiance += throughput * albedo * lightColor * max(0, dot(lightDir, N))
```

这是下一事件估计（NEE）在 **delta 光源**上的退化形式：点光源在立体角上测度为零，BSDF 采样命中它的概率恒为 0，所以直接光与间接光不会重复计数，也因此这里**不需要 MIS**（换成面光源后才需要）。

> 当前光源颜色未除以 $\pi$（相当于把光强整体放大 $\pi$ 倍），且没有 $1/r^2$ 距离衰减，属于硬编码调参，见「已知问题与限制」。

### 俄罗斯轮盘赌

固定弹射深度会让贡献极小的路径白白消耗算力。深度 `i > 2` 后，取 $q = \max(\text{throughput}_{r,g,b})$ 作为继续概率，继续时把权重除以 $q$：

$$
\mathbb{E}[T'] = q\cdot\frac{T}{q} + (1-q)\cdot 0 = T
$$

期望不变，即**无偏**；同时把大量低贡献路径提前砍掉。代码另设 `q < 0.001` 时直接终止——这一步是贡献可忽略的有偏截断，用来避免极小概率的无效追踪。

### 渐进式累积

单帧单样本的方差很大，画面呈明显噪点。对同一像素的第 $n$ 帧结果做算术平均：

$$
C_n = \frac{(n-1)\,C_{n-1} + L_n}{n}, \qquad \sigma_n = \frac{\sigma_1}{\sqrt{n}}
$$

像素噪声按 $1/\sqrt{n}$ 下降：100 帧后噪声约为单帧的 1/10。实现上直接 `imageLoad` 上一帧颜色、`imageStore` 写回均值，不需要额外累积缓冲；`frameIndex` 通过 Camera UBO 的 `params.z` 传入，窗口缩放重建图像时清零。

## 加速结构：BVH

没有加速结构时，一条光线要与所有三角形求交，复杂度 $O(N)$。BVH 把场景划分成二叉树，把期望查询复杂度降到约 $O(\log N)$。

**节点布局（48 字节，`static_assert` 校验）**

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0 | `vec3 boundsMin` | 包围盒下界 |
| 12 | `int leftChild` | 内部节点：左孩子节点下标；叶节点：三角形索引区间起点 |
| 16 | `vec3 boundsMax` | 包围盒上界 |
| 28 | `int rightChild` | 内部节点：右孩子节点下标（叶节点不使用） |
| 32 | `int triCount` | 0 表示内部节点，非 0 表示叶节点三角形数量 |

C++ 侧 `struct alignas(16) BVHNode` 与 GLSL 侧 `std430` 的 `struct BVHNode` 布局一致：`vec3` 按 16 字节对齐，`int` 恰好填进 `vec3` 后的 4 字节空隙，结构体对齐到 16 后总大小为 48 字节。`static_assert(sizeof(BVHNode) == 48)` 保证两边不会错位。

**构建（CPU，`Render::buildBVH`）**

1. 预计算每个三角形的 AABB 与质心；
2. 递归处理索引区间 `[start, end)`：合并节点包围盒与质心包围盒；
3. 三角形数 ≤ 4 或质心包围盒退化时成为叶节点；
4. 否则取**质心包围盒最长轴**为划分轴，用 `std::nth_element`（平均 $O(n)$）按质心中位数划分，递归建左右子树；
5. `triangleIndices` 被就地重排，同一叶节点内的三角形索引在数组中连续存放，提升遍历时的访存局部性。

**遍历（GPU，`traceScene`）**

用深度 64 的显式栈迭代代替递归。每访问一个节点先用 slab 法做 AABB 测试：

$$
t_{\min} = \max(t^{\text{near}}_x, t^{\text{near}}_y, t^{\text{near}}_z),\quad t_{\max} = \min(t^{\text{far}}_x, t^{\text{far}}_y, t^{\text{far}}_z)
$$

命中条件为 `tMax >= max(tMin, 0) && tMin < closest.t`——用**当前最近命中距离**剪枝。三角形求交使用 Möller–Trumbore 算法；命中后若 `dot(ray.dir, N) > 0` 则翻转法线，使几何体双面受光。

## Vulkan 架构

### 模块划分

| 模块 | 职责 |
| --- | --- |
| `Application` | 生命周期编排、主循环、交换链重建流程 |
| `VulkanContext` | instance / 物理设备与逻辑设备 / 队列 / surface / 验证层与调试回调 |
| `SwapchainManager` | 表面格式、呈现模式（优先 MAILBOX）、extent 协商，交换链图像与视图 |
| `RenderPassManager` | 颜色/深度附件与帧缓冲（当前 compute + blit 路径不使用，属于基础层遗留） |
| `CommandManager` | 命令池与每帧命令缓冲 |
| `SyncManager` | 每帧信号量对 + in-flight fence（`MAX_FRAMES_IN_FLIGHT = 2`） |
| `Render` | 计算管线、UBO/SSBO、BVH 构建、storage image、dispatch + blit、累积控制 |

各子系统之间不共享全局状态，而是通过只读的依赖结构体传递句柄：`Render` 的构造函数只接收它真正要用到的设备、交换链、命令缓冲和同步对象。

### 描述符布局

| binding | 类型 | 内容 |
| --- | --- | --- |
| 0 | storage image | `rgba32f` 输出图像（同时作为累积缓冲读写） |
| 1 | uniform buffer | Camera UBO：位置、三轴基向量、`fov` / 宽高比 / 帧号 |
| 2 | uniform buffer | SceneInfo：三角形数量（当前 shader 未使用） |
| 3 | storage buffer | 三角形数组（`vec4 v[3]`，48 字节/个） |
| 4 | storage buffer | BVH 重排后的三角形索引 |
| 5 | storage buffer | BVH 节点数组 |

### 单帧数据流

```
[Host / C++]
  模型 (tinyobjloader) ─► 三角形数组 ─► BVH 构建（中位数划分）─┐
  相机参数 ─► Camera UBO（映射内存直接写）                    │
                                                              ▼
                                        SSBO: triangles / indices / BVH
                                                              │
[GPU / GLSL compute]  8×8 工作组 ─► 每线程一条主光线
                        │  BVH 遍历 + Möller–Trumbore 求交
                        │  命中 ─► 直接光（阴影射线）+ 余弦半球采样下一弹射
                        │  未命中 ─► 天空常数
                        ▼
              rgba32f storage image（与上一帧做滑动平均）
                        │  vkCmdBlitImage
                        ▼
                 swapchain image ─► vkQueuePresentKHR
```

每帧的命令录制顺序：

1. `vkWaitForFences` 等待该帧的 fence，`vkAcquireNextImageKHR` 获取交换链图像（`OUT_OF_DATE` 直接返回给上层重建）；
2. 重置命令缓冲，更新 Camera UBO（host coherent 映射内存，`memcpy` 即可）；
3. storage image 布局 `UNDEFINED → GENERAL`（`SHADER_WRITE`），绑定计算管线与描述符集；
4. `vkCmdDispatch(⌈w/8⌉, ⌈h/8⌉, 1)` 启动整屏积分；
5. storage image `GENERAL → TRANSFER_SRC_OPTIMAL`，交换链图像 `UNDEFINED → TRANSFER_DST_OPTIMAL`；
6. `vkCmdBlitImage`（等尺寸、`NEAREST`）拷贝到交换链图像，再转为 `PRESENT_SRC_KHR`；
7. 提交：等待 `imageAvailable`、发信号 `renderFinished`、以 in-flight fence 作为完成标记，最后 `vkQueuePresentKHR`。

所有布局转换都显式给出源/目标阶段掩码与访问掩码（封装在 `transitionImageLayout` 中），而不是依赖隐式的全管线屏障。

### 选择计算着色器而不是硬件光追

- **算法透明**：`VK_KHR_ray_tracing_pipeline` 会把 BVH 构建与遍历封装进驱动，本项目的目的正是自己实现这两部分，把求交、裁剪、栈管理暴露在代码里。
- **积分模型契合**：路径追踪每个像素的样本相互独立，天然映射为「一像素一线程」，不需要顶点/图元装配；累积平均直接读写同一张 storage image 即可。
- **呈现链路简单**：计算结果就是一张图，`blit` 上屏，不必为一条全屏三角形再搭一套图形管线。

## 项目结构

```
path-tracer/
├── CMakeLists.txt              # 顶层构建：Vulkan/GLFW/GLM、glslc 编译着色器、拷贝模型
├── build_debug_run.bat         # 一键配置 + 编译 + 运行（VS 2026 生成器）
├── assets/
│   ├── shaders/shader.comp     # 路径追踪计算着色器（求交 / 采样 / 积分 / 累积）
│   └── models/cube.obj         # 场景模型（需自行放置，见"构建与运行"）
├── src/
│   ├── main.cpp                # 入口
│   ├── application.{h,cpp}     # 生命周期、主循环、交换链重建
│   ├── render/render.{h,cpp}   # 计算管线、资源管理、BVH 构建、dispatch + blit
│   └── vulkan-base/            # Vulkan 基础层（基于官方教程手写封装）
│       ├── VulkanContext.{h,cpp}
│       ├── swapchainManager.{h,cpp}
│       ├── RenderPassManager.{h,cpp}
│       ├── commandManager.{h,cpp}
│       ├── syncManager.{h,cpp}
│       └── utils.{h,cpp}       # 图像/缓冲创建、内存类型、布局转换、着色器加载
└── third_party/                # tinyobjloader（实际使用）；stb_image.h（为后续纹理预留，暂未接入）
```

## 构建与运行

### 环境要求

- Windows 10/11，支持 Vulkan 的显卡与驱动；
- Visual Studio 2022 或 2026（MSVC + Windows SDK）；
- [Vulkan SDK](https://vulkan.lunarg.com/)（安装后 `VULKAN_SDK` 环境变量可用，`glslc` 用于编译着色器）；
- CMake ≥ 3.20。

GLFW 3.4 与 GLM 1.0.1 通过 `FetchContent` 拉取，首次配置需要网络。

### 编译

```bash
cmake -S . -B build
cmake --build build --config Release
```

（默认使用本机最新的 Visual Studio 生成器；`build_debug_run.bat` 中显式指定了 `-G "Visual Studio 18 2026"` 并构建 Debug。）

构建脚本会自动完成两件事：用 `glslc` 把 `assets/shaders/shader.comp` 编译为 `comp.spv` 放到可执行文件同级的 `assets/shaders/`，并把 `assets/models/` 拷贝到输出目录——因此运行时资源路径是**相对 exe 目录**解析的（`GetExeDirectory()` 基于 `GetModuleFileNameW`）。

### 放置场景模型

程序从 `assets/models/cube.obj` 读取场景（OBJ 三角形网格，由 tinyobjloader 解析，只取顶点位置，忽略 UV/材质）。仓库不附带大模型，运行时请把测试模型放到该路径，文件名可在 `Render::createTriangleBuffer()` 中修改。

> 注意：仓库的 `.gitignore` 中包含 `*.obj` 规则，会连带忽略 `.obj` 模型文件；若要随仓库分发测试场景，需追加例外规则（如 `!assets/models/*.obj`）。

### 运行

```bash
./build/bin/Release/path_tracer.exe
```

或直接双击 `build_debug_run.bat`（使用 VS 2026 生成器编译 Debug 并启动，输出在 `build/bin/Debug/`）。

窗口为 800×600，相机（位置、朝向、60° FOV）与点光源（位置 `(-30, 80, 60)`、颜色 `(1, 1, 0.8)`）及材质反照率（0.8）目前硬编码在 `Render::updateCameraUBO()` 与 `shader.comp` 中，暂未接入交互控制。画面会**逐帧累积收敛**：先噪点明显，随后逐渐平滑。

## 开发历程

按「可运行增量」推进，提交信息遵循 `feat/fix/chore/docs(scope)` 约定，共 17 次提交：

| 阶段 | 时间 | 主要提交 | 交付内容 |
| --- | --- | --- | --- |
| 基础设施 | 10-26 ~ 10-27 | `8c97aa5` `bdb2ec3` `67e252b` | Vulkan 基础层（instance / device / swapchain / command / sync）、`Application` 主循环与 `drawFrame` 骨架 |
| 计算呈现链路 | 11-01 | `da7b1ef` | 计算管线写入 `rgba32f` storage image，`vkCmdBlitImage` 上屏 |
| 相机与求交 | 11-08 ~ 11-09 | `8650036` `8016313` `dc58b13` `1d9e70f` | 构建脚本；Camera UBO 与主光线生成；`Ray` 结构、Möller–Trumbore 三角形求交 |
| 场景与直接光 | 11-13 ~ 11-14 | `90a123c` `8a30bb4` | tinyobjloader 载入 OBJ + 三角形 SSBO；直接光与硬阴影 |
| 路径追踪与累积 | 11-21 ~ 11-23 | `451f15e` `ca3d31e` `3fcf59e` | 蒙特卡洛积分、窗口缩放重建 storage image、多帧渐进累积 |
| 加速结构 | 12-05 | `f0217d2` | BVH 构建、SSBO 上传与 GPU 遍历 |
| 文档 | 12-13 | `4e936f1` `034cb25` | README 与图片路径修正 |
| 正确性修复 | 12-20 | `d5f2cad` | 交换链重建时循环更新全部描述符集的 binding 0，修复第二套 in-flight 描述符集指向已销毁 `VkImageView` 的问题 |

## 已知问题与限制

当前实现刻意保持在「算法主干清晰、便于逐项演进」的规模。以下按「正确性 → 画质 → 工程」列出已知问题：

**正确性与同步（待修）**
- **累积图的布局转换**：每帧把 storage image 以 `oldLayout = UNDEFINED` 转到 `GENERAL`。规范允许 `UNDEFINED` 旧布局丢弃内容，而累积需要读取上一帧结果；当前依赖驱动恰好保留内容。修复方向：让 storage image 常驻 `GENERAL`（`vkCmdBlitImage` 的源布局允许 `GENERAL`），或以上一帧结束时的 `TRANSFER_SRC_OPTIMAL` 作为旧布局。
- **在飞帧共享资源**：`MAX_FRAMES_IN_FLIGHT = 2`，但两个槽位绑定同一个 Camera UBO、写同一张 storage image。两帧同时在 GPU 上时，CPU 改写 UBO 与两帧对累积图的读-改-写存在竞争。修复方向：累积路径改为 1 帧 in-flight，或每帧独立 UBO + 两张累积图 ping-pong 并加屏障。
- **阴影射线**：点光源无 $1/r^2$ 距离衰减，阴影射线也不限制到光源的距离（当前等效方向光）。

**渲染简化**
- 主光线固定从像素中心发射，无抗锯齿；后续引入像素内抖动并纳入累积平均。
- 单点光源；材质为常量反照率；无纹理与顶点法线插值（使用几何面法线）；无色调映射，直接把线性辐射度写入交换链图像。
- 相机与光源硬编码，无交互；相机变化时应清零累积（当前无相机变化，缩放时已清零）。
- 随机种子、分辨率仍为常量；计划改为通用的 `(x, y, frame)` 哈希与分层采样。

**工程**
- 所有缓冲（三角形、索引、BVH）使用 `HOST_VISIBLE | HOST_COHERENT` 映射内存，适合静态小场景；计划改为 staging buffer + `DEVICE_LOCAL`。
- `RenderPassManager` 的颜色/深度附件与帧缓冲不参与当前呈现路径，属于基础设施遗留；`utils.h` 中还残留着从 Demo 工程带来的未使用结构（`Vertex` / `Particle` / `UniformBufferObject` / `MAX_PARTICLES`），待清理。
- 尚未接入 GPU 时间戳查询，也没有性能统计（单帧耗时、MRays/s、BVH 开关加速比）。
- 平台依赖 Windows（`utils.h` 中用到 `windows.h` 与 `NOMINMAX`），Linux 支持需替换 exe 目录解析实现。

## 路线图（按优先级）

1. **正确性**：修复上述剩余的同步/布局问题（累积图布局转换、在飞帧共享资源）；补 GPU 时间戳（`vkCmdWriteTimestamp2` + query pool）统计单帧耗时与 compute 耗时，作为后续优化的度量基准。
2. **加速结构**：SAH（表面积启发式）构建（`Render::surfaceArea` 已预留）→ 遍历时按射线方向近端优先 → CPU 多线程构建 → 下放 GPU compute 并行建树。
3. **采样与光照**：物理正确的 $1/r^2$ 衰减；面光源 + NEE + MIS；像素抖动抗锯齿；顶点法线插值与纹理；metallic-roughness + GGX 微表面 BRDF。
4. **显存与交互**：staging buffer 转 `DEVICE_LOCAL`；轨道相机 / WASD 控制与参数面板（相机变化自动重置累积）；清理 `RenderPassManager` 遗留与 `utils.h` 冗余代码。

## 参考资料

- Matt Pharr, Wenzel Jakob, Greg Humphreys. *Physically Based Rendering: From Theory to Implementation*.
- Peter Shirley. *Ray Tracing in One Weekend* / *Ray Tracing: The Rest of Your Life*（余弦采样、俄罗斯轮盘赌的无偏性）。
- Tomas Möller, Ben Trumbore. *Fast, Minimum Storage Ray/Triangle Intersection*, 1997.
- Ingo Wald. *On Fast Construction of SAH-based Bounding Volume Hierarchies*, 2007.
- [Vulkan-Samples](https://github.com/KhronosGroup/Vulkan-Samples)、[vulkan-tutorial.com](https://vulkan-tutorial.com/)（Vulkan 基础层与计算管线参考）。