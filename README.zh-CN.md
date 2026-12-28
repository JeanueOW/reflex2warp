# Reflex2Warp：ReShade 插件版 Reflex 2 Frame Warp

[English](README.md) | 简体中文

> [!WARNING]
> **独立呈现（Own presentation）不支持 RTSS / MSI Afterburner 监控叠加层。** 使用前请关闭 RTSS，或将游戏加入 RTSS 排除列表并重启游戏。检测到 RTSS 时，插件会自动切换到游戏帧内模式，并保留已保存的偏好。

在 D3D12 + DLSS 的单机游戏里，用 NVIDIA 的 Latewarp（Reflex 2 Frame Warp）转动画面。
默认使用**独立呈现**。插件抓取游戏画面，按显示器刷新率更新视角，并把结果显示在游戏上方的透明覆盖层。也可以手动指定每秒提交次数。
即使游戏锁在 30 帧，视角转动也可以更平滑。有游戏相机和深度时，还能补偿走动带来的画面变化。
HUD 能识别出来时，HUD 保持不动，只转动 3D 画面。
也支持 DLSS 帧生成和多帧生成。插件按帧组匹配相机，时序不可靠时保留原画面。

插件优先从 Streamline 或 DLSS 读取相机矩阵。在兼容的虚幻引擎 4 游戏里，还可以从着色器使用的视图常量中获取相机。缺少矩阵时，请手动设置视野，并用 F9 校准鼠标。关闭帧生成后，插件仍可用 DLSS 深度保护人物，独立呈现还能从背景运动估计转向。

> [!IMPORTANT]
> **实验性项目。** 目前已在 **Monster Hunter Wilds: Ascendance Beta test**（怪物猎人荒野：凌越 测试版）、**Onimusha: Way of the Sword**（鬼武者）、**Vodka**、**Stellar Blade**（剑星）和 **Warhammer 40,000: Darktide**（战锤 40K：暗潮）中测试。普通版《怪物猎人荒野》尚未测试。欢迎[反馈其他游戏的测试结果](https://github.com/JeanueOW/reflex2warp/issues)。

> [!WARNING]
> **只用于单机/离线游戏。** 插件会挂钩游戏的 NVIDIA 库（NGX、Streamline、NvAPI），在有反作弊的联网游戏里可能导致封号。

## 需要什么

- NVIDIA RTX 显卡和较新的驱动（和 warp-lab 一样，驱动里要有 Frame Warp 支持）。
- [ReShade](https://reshade.me) 6.x **完整插件版**（with full add-on support），用最新版（插件用 ReShade API 20）。
- 游戏：D3D12，**DLSS 超分开启**（DLSS 帧生成可以开着）。独立呈现模式下游戏用**无边框窗口**或窗口模式。
- `nvngx_latewarp.dll`：本插件不附带。支持 Reflex 2 Frame Warp 的游戏（比如 THE FINALS）里有这个文件，
  [Warp Lab 的 README](https://github.com/chasmlol/reflex2-warp-lab#1-get-the-reflex-2-files-from-the-finals) 写了怎么只从你自己的 Steam 账号下载 NVIDIA 的那几个文件。测试用的是 310.7.0 版。

## 安装

**从 v0.7.1 或更早版本升级时**，请退出游戏，同时替换 `reflex2warp.addon64` 和 `reflex2warp_input.exe`。v0.7.2 更新了鼠标辅助程序。保留原有的 `Reflex2Warp.ini` 即可。

1. 用 ReShade 完整插件版安装程序把 ReShade 装到游戏 exe 上，API 选 DirectX 12。
2. 从 [Releases](https://github.com/JeanueOW/reflex2warp/releases) 下载最新的 `reflex2warp-v*.zip`，把 `reflex2warp.addon64` 和 `reflex2warp_input.exe` 一起解压到游戏 exe 所在目录（ReShade 的 `dxgi.dll` 旁边）。
3. 把 `nvngx_latewarp.dll` 复制到游戏的 `nvngx_dlss.dll` 所在目录，然后**重启游戏**（NGX 只在启动时找功能 DLL）。
   不知道在哪：先进一次游戏、开 DLSS，打开 ReShade 菜单 → 插件页 → Reflex2Warp，"DLSS folder" 一行就是这个目录。
   虚幻引擎游戏通常在 `Engine\Plugins\...\DLSS\Binaries\ThirdParty\Win64` 一类的目录里。
4. 进游戏，确认 DLSS 开、显示模式是无边框窗口（帧生成可以开着）。

## 使用

- **F8**：开/关 Frame Warp。
- 进游戏后**用鼠标转几下镜头**。能获取相机数据时，插件会测出灵敏度并保存。查看面板 Status 里的 Sensitivity 一行，如果显示 *fallback value*，请按 F9 校准。
- **玩第三人称游戏时**，保持主面板的 **Reduce character ghosting** 勾选，转动镜头时也能保护人物。想让走路、跑步和横移时的背景更平滑，再勾选 **Smooth background motion as you move**。这两项可以独立使用。
- **开启 DLSS 帧生成时**，推荐在 **Presentation** 中选择 **In the game's frames**。在 **Monster Hunter Wilds: Ascendance Beta test** 中实测，这个模式的操作延迟感更低。检测到帧生成后，下拉框下方会显示黄色推荐，选中后变为绿色确认。插件不会自动切换模式。
- **开启帧生成时**，两种模式都会自动选择输入采样时刻，并隐藏 **Latency reduction** 滑块。用鼠标转动镜头时，建议保持 **Use Reflex markers** 开启。插件会限制大幅转动的修正量，减少边缘暴露。游戏帧率低、转向快时，画面仍可能跟不上鼠标。
- **Latency reduction**（关闭帧生成时）：
  - **独立呈现**匹配到当前画面的 Streamline 相机且镜头跟随鼠标时，即使设为 0%，每次提交也会读取最新鼠标位置。请保持 **Use Reflex markers** 和 **Between frames, follow the game's camera** 开启。调高滑块会放宽快速转向时的修正上限，屏幕边缘可能出现更多拉伸。手柄和走动仍跟随游戏相机。
  - **游戏帧内**，0% 让每帧最多追一个游戏帧的新输入（上限 16.7 毫秒），边缘补图宽度限制在屏宽的约 7% 以内。延迟有好几帧的游戏如果一直追到最新输入，快速甩镜头时每帧会转好几度，屏幕边缘露出大片旧画面，近处物体也会出现双影。调高滑块会继续追向最新输入，100% 一直追到最新输入，只受 *Largest correction* 限制。
- 游戏里打开菜单时，如果出现鼠标光标，插件会自动暂停并隐藏覆盖层。
  没有鼠标光标的菜单，插件会检查 *Largest HUD share of the screen*（默认 40%）。关闭帧生成时，之前成功分离过 HUD 的来源超过上限就会触发暂停。开启帧生成时，游戏提供的 UI 透明度遮罩连续三个游戏帧超限才会触发菜单暂停。
  小一些的菜单当作 HUD 保持不动。能否转动半透明面板后的场景取决于游戏提供的 HUD 数据。
- 开启 **DLSS 帧生成**时，面板 **Status** 会显示游戏帧率、含帧生成的帧率和当前倍数。独立呈现还会显示每秒提交的 Warp 次数。倍数来自与游戏相机匹配的 DLSS-G 数据，或根据实际呈现次数估算。
  想让动画最流畅，把游戏锁在"游戏帧率 × 倍数 = 刷新率"，比如 240Hz 时 6x 配 40 帧（见"限制"）。
- **F9**：开始/结束灵敏度校准：按一下，镜头正好转一整圈（360 度），再按一下（会自动切到手动灵敏度）。
- **F10**：把接下来两帧里游戏对"屏幕大小的纹理"做的事（绘制、compute、屏障、拷贝、清屏）写进 `ReShade.log`。
  HUD 没有分离成功时，用它看游戏的 HUD 是怎么画的。
- 按 Home 打开 ReShade 菜单，进入 Add-ons → Reflex2Warp。主面板包含总开关、呈现方式、延迟滑块、第三人称设置和状态。
  菜单打开时鼠标光标可见，插件默认暂停（覆盖层隐藏）；Advanced → Debug 里的 **Test turn** 会给每帧加一个固定转角，菜单开着也生效，用来确认 warp 和 HUD 处理是否正常。
- 设置保存在插件旁边的 `Reflex2Warp.ini`（没有这个文件时，会读一次旧版本存在 `ReShade.ini` `[Reflex2Warp]` 段里的设置）。

### 设置说明

| 设置 | 作用 |
|---|---|
| Presentation | **Own presentation**（默认）按显示器刷新率或手动设定的频率更新视角。**In the game's frames** 对游戏和帧生成提供的每张画面最多 warp 一次，保持原有的输出帧率。 |
| Latency reduction | 只在关闭帧生成时生效。独立呈现下，匹配到当前画面的鼠标转向在 0% 时就会使用最新输入，调高可增大修正幅度。游戏帧内模式下，0% 最多追一个游戏帧的新输入，100% 追到最新输入。 |
| Draw ahead | 默认 0.70。Page Up / Page Down 每次增减 0.10。停手或反向时镜头如果仍会回弹，请调低。 |
| Draw ahead vertically too | 默认关闭。上下移动或画圈移动鼠标时，如果手、武器或画面边缘闪烁，请开启。 |
| Show pictures evenly | 默认开启，用于游戏画面内模式下的帧生成。每张画面都在游戏交出后的同一固定时间显示，交出时间因此均匀。插件只在自己用游戏帧内模式 warp 时才拒绝 DLSS-G 的 flip metering 更改，因此 DLSS-G 逐张交出画面，而不是一次全部交出，这样每张画面都能用上更新的鼠标输入。 |
| **Third-person games → Reduce character ghosting** | 默认勾选。利用游戏深度和第三人称环绕距离，减轻转动镜头或横移时的人物滑动和重影。手动开启的第一人称武器遮罩优先生效。 |
| **Third-person games → Smooth background motion as you move** | 默认关闭。第三人称游戏需要勾选此项，走路、跑步和横移时背景才会平滑移动。关闭时只修正镜头转动。 |
| **Frame Generation → Multiplier** | 默认 **Game's setting**（按游戏设定）。可选 2x 到 6x，即游戏每绘制一帧，屏幕上显示几张画面。适用于使用 Streamline、但菜单里只有帧生成开关的游戏。选择后立即生效，上限取决于显卡和 NVIDIA 的 `nvngx_dlssg.dll`；倍数高于 2x 需要 RTX 50 显卡。如果游戏用的是旧文件，而 NVIDIA 已经在这台电脑上下载了更新的版本，选择更高倍数时，插件会把新文件放进游戏的 Streamline 文件夹，下次启动游戏时生效。游戏原来的文件保留在同一文件夹，名为 `nvngx_dlssg.old.dll`（之后的备份依次是 `nvngx_dlssg.old2.dll`、`nvngx_dlssg.old3.dll` 等）。要还原时，先把 **Multiplier** 改回 **Game's setting**，删除新的 `nvngx_dlssg.dll`，再把 `nvngx_dlssg.old.dll` 恢复回原名。每多一张画面都会占用显卡时间，游戏本身的帧率也会下降，请选择刚好能跑满屏幕刷新率的最低倍数。 |
| Advanced → Presentation → Warp submissions per second | 仅独立呈现生效。默认 0 跟随显示器，手动可设 1–500。在 240 Hz 屏幕上可试 360 或 480。提交频率越高，GPU 开销越大。 |
| … Tell the NVIDIA driver the presenter runs outside the game's frames | 告诉 NVIDIA 驱动呈现队列属于带外队列，方便 Reflex 区分呈现工作与游戏帧。 |
| … NVIDIA low-latency queue | 默认开：建呈现队列前调用 NVIDIA 的低延迟队列提示（`NvAPI_D3D12_SetCreateCommandQueueLowLatencyHint`，驱动给 DLSS 帧生成的队列用的保留接口），让呈现线程的 GPU 工作在游戏占满 GPU 时更容易排上。改了立刻重建队列 |
| … Frames queued ahead (FG) | 关闭帧生成时自动用 1，目标为下一个可用的刷新时刻。开启帧生成时默认 2，可设 1–3。每增加一档，目标时间就提前一个提交间隔。 |
| Advanced → Camera → Measure the sensitivity | 默认开：从游戏相机自动测灵敏度。关掉后可以手填或用 F9 转一整圈校准（F9 校准会自动切到手动） |
| Advanced → Camera → Use UE4 view matrices when the game supplies no camera | 实验功能，在使用标准虚幻游戏目录结构的游戏中默认开启。关闭后可与原来的鼠标和运动矢量方案对比。 |
| Advanced → Camera → Field of view from the game | 使用 Streamline、DLSS 或已匹配的 UE4 视图提供的投影矩阵。无法获取时使用手动视野，默认为水平 90°。 |
| Largest correction | 每张画面的最大修正角。开启帧生成时，插件还会根据视野和深度数据限制转角。 |
| Advanced → Camera → Between frames, follow the game's camera | 两种呈现模式均默认开启。手柄转向和走动跟随游戏相机。开启帧生成并用游戏帧内模式时，只跟随 XInput 摇杆；其他控制器仍像以前一样跟随相机。关闭后只跟随鼠标，绕估出的环绕中心转动。 |
| … and its movement (warp for movement) | 移动 Warp 总开关，默认开启。第一人称可直接使用，第三人称还需勾选主面板的 **Smooth background motion as you move**。关闭后两种视角都只修正转动。 |
| Use the game's depth / Third-person pivot | **Auto (camera or scene depth)** 从相机或场景深度估计环绕距离。拿到匹配的 Streamline 相机和深度时，还会估计偏肩位置。缺少相机矩阵时，环绕距离是相对值，可能随投影变化。虚幻引擎游戏里，手动环绕距离的单位是米；以厘米保存的旧值应除以 100。 |
| Use Reflex markers | 用 Reflex 标记估计游戏读取鼠标的时刻。独立呈现或开启帧生成时，如果匹配到当前画面的 Streamline 相机但缺少标记，就取相机数据到达时的鼠标计数。 |
| Keep the HUD in place | HUD 分离总开关。建议同时开启 *HUD-less picture from Streamline or DLSS-G* 和 *Copy the picture before the HUD is drawn*，让插件在插帧前识别 UI 绘制。 |
| HUD colour difference / border / largest share | 调整颜色差异阈值、遮罩外扩像素和 HUD 占屏上限。未开帧生成时，若之前能正常分离 HUD，超限时会按大菜单处理并暂停 Warp，否则整张画面可能一起转动。开启帧生成时，GPU 会在使用前检查每张差异遮罩。 |
| Keep the first-person weapon in place | 用 DLSS 的深度把近处（武器/手）标成不转动，默认关，需要调 Weapon depth |
| Advanced → Frame generation and artefacts → Warp with DLSS Frame Generation on | 默认开启。按生成画面在帧组中的位置插值相机。关掉后，帧生成运行时 Frame Warp 暂停 |
| … Clean warp (experimental) | 默认 **Auto**，目标时刻已有相机或鼠标记录时，尝试减轻小角度转向的点状边缘。**Prefer for small turns** 也允许固定实时或预测视角，可能增加输入延迟。**Off** 始终使用矩阵缓冲区。 |
| … Edge blur | 默认关闭（`EdgeBlur=0`），保留 Latewarp 原生边缘过渡。非零时沿转动方向柔化暴露的边缘，避开识别出的 HUD 和受保护的前景，最大值为 2。 |
| … First-person near exclusion | 默认 0.75（0 关）：虚幻引擎游戏里单位是米，其他游戏是游戏单位（一般也是米）。只对第一人称镜头，比这更近的东西（手、武器）不 warp。开启帧生成、使用 DLSS 运动矢量且深度来自 DLSS 自己的副本（没有 Streamline 深度标签）时，插件会根据运动把眼前的墙或灯与武器区分开，让它们随场景一起 warp。转动时长武器的前端仍被拖动的话，可以调大 |
| Show (Debug) | 洋红色标出 HUD，绿色标出人物或武器遮罩。选好后关掉 ReShade 菜单查看。 |

`Reflex2Warp.ini` 里还有 `PresentMode`（1 独立呈现 / 0 游戏帧内）、`PresentFpsCap`（0 跟随显示器，面板范围 1–500）、`PresentLowLatencyQueue`、`PresentQueuedFrames`（1–3）、`LatencyReduction`（0–1）、`DrawAheadVertical`（1/0）、`ShowEvenly`（1/0，默认 1）、`FrameGenerationMultiplier`（2–6，0 为按游戏设定）、`FollowGameCamera`、`WarpMovement`（1/0）、`WarpMovementThirdPerson`（1/0）、`ProtectCharacter`（1/0，默认 1）、`FrameGenerationSupport`（1/0）、`HudRepair`（1/0，默认 1）、`EdgeBlur`（0–2）、`NearExclusion`、`SensitivityAuto`、`GameSmoothingOff`（1/0，仅 Atomic Heart）、`ViewTrace`（1/0，默认 0：至少写满 500 张画面且帧生成停止时，把每张画面的视角依次写入 `Reflex2Warp_views0.csv` 到 `Reflex2Warp_views3.csv`）、`TraceKey`（默认 121 = F10）。

### Draw ahead

转动镜头时，插件用最近约 12 毫秒的鼠标报告估算移动速度和减速快慢。预测时间等于输入到 Warp 的耗时乘以设定比例，再减去 Latency reduction 带来的采样延迟。游戏绘制的视角越接近最终视角，Warp 需要修正的角度就越小，画面边缘露出的部分也越少。设为 0 可关闭。

手停下或反向时，已经在途的游戏画面无法撤回。因此提前量有上限：手按近期最猛的减速能停住的距离，加上 Warp 能转回的小角度。快速来回甩动时的提前量会比匀速转动时小。

插件修改游戏读取的相对鼠标报告，因此游戏自己的镜头和瞄准方向都会提前。停手后，插件会精确扣回多加的计数。在游戏画面内配合帧生成使用时，warp 会把每张画面修正到预测时刻鼠标的真实位置，这样预测误差不会变成忽快忽慢的步子。有些游戏会平滑鼠标：每帧只让镜头转过一部分，剩下的留给下一帧。插件会在你转动时测出这个比例，并从镜头真正到达的位置开始修正。测出这个比例需要 Streamline 相机加 Reflex 标记，这项修正只在开启帧生成或独立呈现模式下使用。任何通过插件进程内 Raw Input 路径读取鼠标的引擎都能使用此功能。辅助进程和缓冲式 Raw Input 不支持预测，手柄也不参与预测。

**Draw ahead vertically too** 默认关闭，因为游戏会丢弃超过俯仰上限或下限的移动量，扣回时镜头就会回弹。插件会在你碰到上限或下限时记住它，之后不再越过它提前；俯仰上限只有在有 Streamline 相机和 Reflex 标记时才能学到。关闭时，上下方向只能靠 Warp 修正。快速画圈时所需的角度可能超过允许的修正量，手和武器周围就会闪烁。

### 如何看提交频率和相机来源

**Warp** 表示每秒成功提交的次数。打开 ReShade 后如果覆盖层暂停，**Last active Warp** 保留最近一次读数。**Distinct pictures used** 统计每秒用到的新源画面，**Refresh** 显示屏幕刷新率。实际提交频率受 GPU 和 Windows 合成器影响，部分更新可能在屏幕刷新前被跳过。240 Hz 屏幕每秒提交 480 次，物理刷新率仍是 240 Hz，人物动画也不会因此多出新帧。

看到 **UE4 view matrices**，说明插件从 D3D12 视图常量中匹配到了游戏相机。两种呈现模式都会核对投影、可用的渲染尺寸和采样偏移，再与本次 DLSS 深度配对。此时 Streamline 仍可能显示 *no current camera constants*。在 **Status** 的 **UE4 view** 一行可以查看匹配帧数和漏帧原因。当前支持使用反向深度的 UE4 透视相机。游戏自定义了矩阵布局、常量只能由 GPU 读取或有多个视图同时符合条件时，可能无法匹配。

关闭帧生成后，在 **Own presentation** 中把 **Latency reduction** 设为 0% 时，UE4 画面的每次刷新都沿同一条时间线推进。DLSS 时间戳可能有几毫秒的偏差，30 帧画面在 240 Hz 屏幕上会交替停留 7、8 或 9 次刷新。因此新画面的第一次刷新可能略早于它自己的相机，这样换帧时不会原地停一下或跳两步。偏离稳定节奏超过 4 ms（或四分之一帧）的时间戳按实测值处理。

看到 **DLSS relative depth (no camera matrices)**，说明插件拿到了与当前画面匹配的 DLSS 超分辨率深度，游戏没有提供相机矩阵。关闭帧生成、使用自动环绕中心并勾选 **Reduce character ghosting** 后，两种呈现模式都可以保护人物。**Last character mask  depth only** 表示已用上深度遮罩。切镜或短暂丢失深度时，插件可能保留一张原画面。

在 **Own presentation** 中，保持 **Between frames, follow the game's camera** 开启，先把 **Latency reduction** 设为 **0%**。**DLSS background in the last active second** 下面显示上一秒有多少张画面采到了运动矢量，其中多少张用来估计转向。插件检查左右两侧远景运动是否一致。场景物体大幅移动或快速转向时仍有误差，这种估计无法还原真实相机平移。估计不可用时和 **In the game's frames** 模式下，这条路径使用鼠标转向。拿到游戏相机矩阵后优先使用矩阵。

状态栏显示 **Direct DLSS** 时，插件会匹配同一次 DLSS 调用中的相机和深度。缺少对应相机或切换镜头时可能暂停修正。没有深度时只做小角度转动，暂停平移。

使用过肩镜头时，可以站在原地左右转动镜头，再略微抬头、低头。若连续几帧相机数据指向同一个偏离画面中心的支点，**Status** 会显示 **Off-axis pivot**。转动时，相机会绕这个支点移动。这个做法参考了 [Frame Warp v0.5.0](https://github.com/chasmlol/reflex2-framewarp-reshade/blob/v0.5.0/README.md#third-person-cameras) 的相机计算。Reflex2Warp 从游戏相机的运动估算偏移，无法确认时退回原来的环绕距离。要单独对照镜头转动的效果，保持 **Third-person pivot** 为 **Auto**，关闭 **Third-person games** 下的两项即可。

开启 **Reduce character ghosting** 并使用自动环绕距离时，如果相机位置无法确定转轴，插件会尝试从连续几帧中部的前景深度估算距离。**Status** 中的 **from scene depth** 表示正在使用这个估计值。短暂漏采时会保留已确认的距离，仍用当前帧深度重新计算遮罩。此时如果整帧缺少匹配的深度，插件会保留原画面，避免人物突然跟着背景移动。切换镜头后会重新估算。

打开 **Advanced → Debug → Show** 中的绿色遮罩视图，可以检查人物是否被覆盖。主体被遮挡或深度接近背景时可能漏判，附近的物体也可能被一起保护。ReShade 日志中的 `automatic foreground` 会汇总自动模式下生成遮罩的帧数、沿用距离的帧数、缺失深度的帧数和保护中断情况。生成遮罩并不能保证覆盖了整个人物。

关闭帧生成并将 **Own presentation** 的 **Latency reduction** 设为 **0%** 时，如果有第三人称遮罩，并且相机样本覆盖目标时刻或连续转动速度稳定，插件会放宽水平转动的补偿上限。快速转动时屏幕两侧可能露出更多旧画面。

直接读取 DLSS 相机且没有 UE4 视图矩阵时，关闭帧生成并将 **Own presentation** 的延迟降低设为 **0%**，每张新画面的第一次提交会保留原始视角。**Turn changes** 统计后续提交中远景中心的估算转动位移变化达到 0.25 像素的次数。**In the game's frames** 统计提交时修正量达到该阈值的帧数，GPU 执行前仍可更新。**Peak turn** 是最近一秒有效呈现中的最大转角和估算位移。它们反映镜头修正幅度，无法衡量人物动画帧率或实际输入延迟。

直接读取 DLSS 时，相机时间戳来自渲染阶段。关闭帧生成后，帧内模式从当前画面的相机时刻起最多向前预测 16 毫秒。鼠标输入与实测转向一致时才会微调预测。自动档有深度时保持使用同一条矩阵缓冲区路径，减少渲染路径切换带来的跳动。

### 如何查看 Clean warp 是否生效

`Reflex2Warp.ini` 中的 `CleanWarp` 可选 0（Off）、1（Auto，默认）和 2（Prefer for small turns）。旧配置里没有这一项时自动采用默认值。

**Status** 里的 **Clean warp** 显示最近一秒有效 Warp 中使用固定相机的比例。鼠标悬停在下方的原因上，可以查看各项占比。**0% 也可能正常**。例如在 **In the game's frames** 模式下关闭帧生成时，Auto 会在本帧的上限内持续更新输入，直到 GPU 执行 Warp（见 **Latency reduction**）。在 **Own presentation** 模式下，如果已到预计刷新时刻，或最近的 GPU 等待时间超过剩余时间，Auto 也会继续更新视角。

快速转向、视差较大或绕角色转动时缺少人物遮罩，也会保留这种更新方式。如果运行时拒绝固定相机，后续画面会沿用原路径，直到重新创建 Frame Warp。

## 它怎么工作

- **Latewarp 走游戏自己的 NGX**：挂钩 `_nvngx.dll`，在游戏的 NGX 上下文里直接创建 Latewarp（功能 15）并调用，
  插件不自己初始化 NGX。所以 `nvngx_latewarp.dll` 必须在游戏 NGX 的搜索路径里（`nvngx_dlss.dll` 旁边）。
- **D3D 对象跟 NGX 用同一个设备**：ReShade 完整插件版会包装 D3D12 设备和描述符堆，插件的命令列表、堆、管线都从
  "游戏交给 NGX 的命令列表"所属的设备创建，通过 ReShade 的代理录制，再在原生队列上执行。
- **独立呈现**：
  1. 游戏每次 Present 时，插件在游戏队列上抓取成品画面或无 HUD 画面、HUD 层、可选的人物或武器遮罩、深度和相机数据。
     插件轮换使用多组纹理，让呈现线程能在 GPU 渲染下一帧时继续读取当前画面。
  2. 插件自己的呈现线程有一个**独立的高优先级 D3D12 队列**和一个盖在游戏客户区上的**透明、点击穿透的置顶窗口**
     （DXGI HWND 翻转交换链，优先使用游戏的格式和色彩空间，必要时转换为 scRGB）。
  3. 呈现线程用高精度计时器按游戏所在显示器的刷新率或手动上限节流。提交时同步间隔为 0，系统支持时允许撕裂。每次取 GPU 已经做完的最新帧，开帧生成时按顺序选取画面。Latewarp 把视角转到目标方向，然后呈现线程将结果画到覆盖层并提交。
     面板里的 **Distinct pictures used** 是每秒用到的新画面数，正常应接近源画面率（含帧生成）和实际提交率中较低的一个。
     **Source age** 估计从源画面的输入参考时刻到首次呈现目标的时间。**Last active mouse sample** 显示最近一次有效统计中，有多少次提交使用了匹配的实时鼠标输入，以及重复提交同一画面时有多少次转向变化达到远景中心的 0.25 像素。这些数值无法测量从输入到屏幕显示的实际延迟。
     游戏不在前台、出现鼠标光标、1 秒没有新帧时，覆盖层自动隐藏，看到的就是游戏原本的画面。
  4. 呈现队列先尝试"全局实时"GPU 优先级（Windows 只允许以管理员身份运行的进程用），不行就用"高"；建队列前调用 NVIDIA 的低延迟队列提示，
     建好后通过 NvAPI 告诉驱动它是带外队列；呈现线程用 MMCSS（Games）调度。
     **Frames queued ahead (FG)** 开启帧生成时默认为 2，目标时间提前一个提交间隔。关闭帧生成时自动用 1，不再额外提前目标时间。面板里的 **Queue setting** 是设置值，实际排队时间还取决于 GPU 和系统合成。
     面板里的 **late frames** 是相邻两次提交间隔超过目标间隔 1.5 倍的比例，游戏把 GPU 占满时会升高。
     presenter GPU work 一行是用 GPU 时间戳测的：呈现线程的工作提交后过多久 GPU 才开始做（中位数和 90% 分位）、做了多久。
- **关闭帧生成时的独立呈现相机跟随**
  匹配到同一帧的 Streamline 相机和输入时，插件保存该帧的鼠标计数与取样时间。每次提交前都会重新读取鼠标，使用相对于该帧的差值算出转向。重复使用同一张画面时也会更新。第三人称转向时，先从相机位移中扣除环绕分量，再按最终转角绕人物旋转一次。
  手柄转向和走动继续使用游戏相机插值，超出已知范围时最多向前预测一个游戏帧（不超过 50 ms）。相机无法匹配时，插件会根据可用数据回退到相机插值、直接读取 DLSS 或鼠标历史。
  移动按渲染时相机的水平右方、世界的上方、水平前方三个方向算，近处物体的视差来自游戏的深度。没有相机数据时，独立呈现可以在关闭帧生成且有匹配深度时估计背景转动，其余情况下依靠鼠标转向。
- **帧生成**按 Reflex 呈现标记分组。插件按生成画面在组内的位置，在相邻两个真实帧的相机之间插值，估计这张画面的原始视角。
  跟随匹配的 Streamline 相机时，鼠标转向以组末真实帧为基准。插件把相机、输入时刻和鼠标计数一起保存，先算出这张画面与真实帧的视角差，再叠加后续鼠标移动。Reflex 标记用于估计游戏读取鼠标的时刻；有些游戏（虚幻引擎 4）在标记之后才读取，插件会根据相机判断并改用稍后的计数。缺少标记时用相机数据到达时的采样。如果无法配对，可以跟随游戏相机的实测转动。纯鼠标模式会对参考计数做插值。
  **游戏帧内**模式会比较组内的实际提交间隔和预计显示间隔。若同组画面集中提交，较早显示的画面会选用较早的鼠标采样。插件在 GPU 即将执行符合条件的鼠标 Warp 时再取一次输入，无法更新时保留提交时的视角。**独立呈现**在每次刷新提交前取样。两种模式都让 Warp 和边缘补图共用同一视角。
  `ReShade.log` 中的 `FG mouse` 记录 GPU 执行前更新次数、其中实际改变转角的次数、沿用提交视角的次数和独立呈现的鼠标刷新次数。这些计数无法直接测出操作到显示的延迟。
  动态多帧生成的倍数可以逐组变化。如果 DLSS-G 提供了生成帧序号、数量和相机变换矩阵，插件会核对近期的 Streamline 相机。只有矩阵唯一匹配且呈现标记指向同一帧时，才采用该组报告的倍数。数据缺失或匹配不唯一时，仍按呈现次数估算。组内不会中途改倍数。
  如果游戏只在提交 Streamline 标签时提供深度、运动矢量或无 HUD 画面，插件会尽可能按帧编号保存快照，供同组画面共用。相机不连续或人物保护所需的深度已过期时，跳过本次补偿。
  有些游戏给深度和无 HUD 画面打标签时不带帧号。如果标签在呈现时仍然有效，且游戏紧接着在同一线程、同一视口提交了带帧号的相机，插件会尝试按该相机配对。只在匹配帧组的第一张画面读取游戏资源，组内后续画面使用插件保存的副本。标签自带的帧号优先。
  游戏没有给 Streamline 标记深度时，插件按 Reflex 呈现标记为每组画面匹配 DLSS 超分辨率深度。如果 GPU 还在写入本组深度，生成帧可以暂用上一组的深度和人物遮罩。仅限帧号相邻、镜头连续且数据不超过 100 毫秒的情况。游戏原帧不会借用上一组数据。
  如果 Streamline 提供同帧、全尺寸的 UI 透明度和无 HUD 画面，两种呈现模式都会逐像素保留透明度，**HUD border** 不会扩大文字边缘。开关帧生成都适用。生成帧中的头顶姓名等移动标签可能仍在上一帧的位置。有连续两张原帧可供比对时，插件会根据当前画面中的字形选择一张完整遮罩。刚出现的半透明文字跨过明暗交界时仍可能有色边。
  开启帧生成后，如果收不到 Streamline 的无 HUD 标签，插件可直接从 DLSS-G 采集全尺寸无 HUD 画面和 UI 透明度。使用这一路数据时，**Status** 会显示 *DLSS-G UI alpha*。如果数据短暂中断，插件可能保留原画面，避免 HUD 跟着镜头移动。
  在 SDR 下，两种呈现模式都读取 DLSS-G 界面图层每个像素的透明度。插件对比同一次 DLSS-G 调用中带 HUD 和不带 HUD 的画面来计算界面颜色，避免单独的界面贴图颜色不匹配。接近不透明的文字保持固定，半透明底板后的场景仍能随镜头移动，**HUD border** 不会扩大这个图层。缺少带 HUD 的参考画面或格式不匹配时，插件会用当前画面和无 HUD 画面估算颜色，快速转动镜头时可能有偏差。**HUD border** 仍适用于 HDR 下直接从 DLSS-G 采集的遮罩和通过画面差异估算的遮罩。插件只在 SDR 下、且画面是成对画面时才把修正后的 HUD 副本交给 DLSS-G，生成画面里不再留下淡色界面的点状重影（**Give Frame Generation a finer HUD mask**，`HudRepair`；HUD 闪烁时可关闭）。如果游戏 UI 遮罩漏掉的部分超过屏幕的四分之一，就当作整幅画面上的效果，留给场景画面。跟随场景中物体的界面（如物品、任务标记）会随场景移动，不再固定在屏幕上。弹窗这类大面板作为整体处理：要么固定在屏幕上，要么一起移动。
  在 `ReShade.log` 中，`FG UI inputs:` 分别统计有配对参考画面（`paired with backbuffer`）和仅使用透明度估算颜色（`alpha only`）的 SDR 画面数。如果出现卡顿，可搜索 `Latewarp NGX EvaluateFeature:`，查看耗时达到 20 毫秒的调用和相应的呈现模式。该时间包含 CPU 等待其他插件的时间。
  缺少原生 UI 透明度时，如果游戏短暂提供无 HUD 画面，随后在副本上绘制 UI，插件会在插帧前对比这两张画面。识别成功时，**Status** 会显示 *paired before interpolation*。无法配对时，插件会根据帧组时序推定原帧。生成帧共用这张差异遮罩，UI 颜色取自各自的画面。
  差异面积超限时，插件可以短暂沿用最近的有效遮罩，新出现或移动的界面元素可能稍晚才被识别。**独立呈现**下，若两张遮罩都超限，或原本可用的 HUD 数据短暂缺失，插件会保留当前画面，重复刷新时不再转动它。此时背景可能暂时没那么流畅。游戏完全不提供无 HUD 画面时，插件仍可对整张画面做 Warp。
- **鼠标与相机跟随**会分开比较水平和垂直方向的输入与镜头转动，允许游戏延后响应。鼠标左右折返后回到原位也算移动。使用 Streamline 相机时，自动校准会用匹配的输入计算灵敏度，跳过折返幅度大的区间，取最近 31 段有效测量的中位数。
- **游戏帧内模式**在 Present 时直接更新后缓冲。关闭帧生成时，鼠标转向用鼠标计数，手柄转向跟随游戏相机。**Latency reduction** 为 0% 时，最多从这一帧自己读输入的时刻往后追一个游戏帧（上限 16.7 ms），调高后继续追向最新输入。
  开启帧生成时，插件会根据视野、深度和 *Largest correction* 限制修正角。小幅转动保留完整修正。快速折返时，用净转角确定方向，再根据鼠标往返走过的总距离限制幅度。为避免屏幕边缘出现大片缺失，快速甩动时镜头可能仍会落后于鼠标。生成画面前后的相机不连续时，保留原画面。
- 两种模式都可以通过矩阵缓冲区更新视角。**Clean warp** 会在录制命令时直接给出两个相机的矩阵，适用于转角小于 1.9° 且预计视差很小的画面。绕角色转动时，相机本身的位移也算在内。这些阈值来自 Latewarp 310.7.0 的合成场景测试，具体渲染方式由运行时决定，其他版本的表现可能不同。
- **Reflex 标记**只认游戏自己的：插件自己线程上发出的，以及帧号没有被游戏开始过（这一帧没有 SIMULATION / INPUT 标记）的 PRESENT 标记都忽略。
  覆盖层的 Present 也会被 Streamline 的钩子记成 Reflex 帧，帧号涨得比游戏快得多（实测游戏 30 帧时每秒涨 250 左右），
  以前会让插件认错屏幕上是哪一帧、对不上那一帧的相机。`ReShade.log` 的 `capture:` 行最后写着忽略了多少。
- **鼠标**使用进程内高优先级线程接收 Raw Input，向游戏窗口转发鼠标消息。插件分别记录最新到达的计数和游戏成功读取的计数。面板显示 `running (in-process Raw Input)` 时，前者用于提交前更新视角，后者用于匹配游戏相机。游戏没有逐包注册、改用缓冲读取或接管失败时，插件使用 `reflex2warp_input.exe` 共享内存。
- **关闭帧生成时**，插件按以下顺序查找无 HUD 画面。
  1. 游戏这一帧给 Streamline 的 HUD-less 标签（做了帧生成的游戏一般都有；插件会在日志里记下游戏发过的每种 Streamline 标签）。
     标签纹理比屏幕大时（比如 2560x1600 里放 2560x1440 的画面），按标签里的区域拷；
  2. 在游戏开始画 HUD 之前拷一份：
     - 游戏把整幅画面画到后缓冲，然后开始 alpha 混合、无深度测试的绘制，就在第一笔之前拷；
     - 游戏在自己的纹理里合成最终画面再拷到后缓冲，就在那张纹理的第一笔 HUD 绘制前拷；
     - 游戏把整幅画面画好后，再用 **compute shader 把 HUD 叠上去**（RE 引擎，比如 Monster Hunter Wilds: Ascendance Beta test：画面纹理 渲染目标 → 着色器资源 → UAV）：
       在它切换成 UAV 的那一刻拷；
  3. 很久以前打过的 HUD-less 标签（有的游戏只在创建纹理时打一次）。
  如果差异面积超过上限，且该来源之前成功分离过 HUD（占屏 0.5% 到上限之间），插件会按大菜单处理，暂停 Warp 并继续测量。否则插件会暂时停用这个来源，整帧可能随镜头一起转动。可在 `ReShade.log` 中搜索 `HUD:` 查看判定结果。

## 限制

- 两种模式都能根据**游戏相机**修正视角，支持鼠标、手柄和键盘移动。
  游戏里的物体和角色动画仍然是游戏帧率（开帧生成时是帧生成的画面速率），走动时近处物体边缘会有补洞的痕迹。
  第三人称角色跟着相机一起跑，如果按相机的移动 warp，角色会被当成不动的场景：两帧之间往反方向滑一点，新帧出来再跳回去（横向跑动最明显）。
  **Reduce character ghosting** 根据环绕距离和深度估计人物范围。转动几次镜头后，插件可以自动估计环绕距离。有同帧的 Streamline 运动矢量时，插件会为每张生成帧单独估计人物轮廓，也适用于围绕静止人物转动镜头的情况。
  切镜或缺少匹配的运动矢量时只用深度，附近的物体可能一起被固定，细发和被遮挡的部分也可能漏掉。
  人物保护对转动和移动都有效，角色动作依然按游戏或帧生成实际提供的画面更新。
  插件通过游戏给出的相机数据跟随手柄转向和走动，最多向前预测一个游戏帧（不超过 50 ms），不会直接读取摇杆。
  在游戏画面内配合帧生成使用时，不是由鼠标或 XInput 摇杆引起的移动（过场动画、下落、鼠标静止时走动）保持帧生成画出的位置，画面才会均匀。其他控制器仍像以前一样跟随相机。
- 默认提交频率下开着 DLSS 帧生成时，覆盖层按刷新周期提交画面。游戏帧率 × 倍数低于刷新率时，每张画面交替显示 1 次或 2 次刷新
  （240Hz 上 30 帧 × 6 = 每秒 180 张），所以动画（比如第三人称角色）看起来不如在可变刷新率显示器上只开帧生成时均匀。
  把游戏锁到"游戏帧率 × 倍数 = 刷新率"（240Hz 时 40 帧 × 6），或者把显示器刷新率设成这个乘积。
- 只支持 D3D12，必须开 DLSS。
- 独立呈现用的是盖在游戏上的窗口：独占全屏下可能不工作，用无边框窗口。
- 游戏不锁帧、GPU 占满时，呈现线程要和游戏抢 GPU，可能达不到目标提交频率（面板 late frames 升高、画面顿挫）。
  插件用了能用的最高队列优先级、NVIDIA 的低延迟队列提示和提前排队，但 Windows 的 GPU 调度不能保证马上插队；
  可以给游戏限帧，为 GPU 留一点余量。开着帧生成时也可以把 **Frames queued ahead (FG)** 调到 3。
  呈现线程每次提交都要做一次 Latewarp，占用的 GPU 时间会让不锁帧的游戏帧率略降（面板里 presenter GPU work 的 takes × 每秒提交次数）。
- HUD 识别不是万能的：有的游戏 HUD 会跟着转，或者半透明面板后面的画面不转。用 Debug → HUD 视图检查，或者按 F10 看日志。
- 武器遮罩是简单的深度阈值，不同游戏要调。

## 测试过的游戏

| 游戏 | 说明 |
|---|---|
| Monster Hunter Wilds: Ascendance Beta test（怪物猎人荒野：凌越 测试版） | RE 引擎。无 HUD 画面在游戏开始画 HUD 之前拷下。无边框窗口，`nvngx_latewarp.dll` 310.7.0。帧生成关和开（2x 到 6x）都测过。没有在普通版的怪物猎人荒野上测试过。 |
| Onimusha: Way of the Sword（鬼武者） | RE 引擎，装了 REFramework：它会把游戏的 DLL 记成 `_storage_` 里的副本，从 v0.4.1 起插件到自己真正所在的目录找鼠标辅助程序和设置。无 HUD 画面在游戏开始画 HUD 之前拷下。HDR 输出（RenoDX）正常，`nvngx_latewarp.dll` 310.7.0。 |
| Vodka | 开启和关闭 DLSS 帧生成时均测试过两种呈现模式，包括 6 倍多帧生成。 |
| Stellar Blade（剑星） | 实测在 Streamline 没有提供相机常量时仍能识别 UE4 相机。可在 **Status** 中查看 **UE4 view matrices**。同时使用 DLSS 5 插件和帧生成时，请留意转镜头时的 HUD 偏色和独立呈现下的卡顿。 |
| Warhammer 40,000: Darktide（战锤 40K：暗潮） | 关闭 DLSS 帧生成时，实测用手柄转动镜头可正常触发 Warp。请保持 **Advanced → Camera → Between frames, follow the game's camera** 开启。开启帧生成时曾出现跳过 Warp 的情况，v0.7.3 的修复仍待实机复测。 |
| Atomic Heart（原子之心） | 虚幻引擎 4，第一人称。走动时的镜头会被误判成第三人称环绕，所以在这个游戏里 **Third-person pivot** 的 **Auto** 固定按第一人称处理，手和武器由 **First-person near exclusion** 保持不动。即使引擎的 `bEnableMouseSmoothing=False`，这个游戏仍会平滑鼠标。插件还会在 `%LOCALAPPDATA%\AtomicHeart\Saved\Config\WindowsNoEditor\Engine.ini` 里写入游戏自己的 `ah.Input.EnableMouseSmoothing=0`，并在同一文件夹的 `Input.ini` 两个段落里写入 `bEnableMouseSmoothing=False`，下次启动游戏时生效。设 `GameSmoothingOff=0` 则不改游戏文件。游戏菜单里没有倍数选项，默认安装只能 2x，更高倍数请在 **Frame Generation → Multiplier** 里选择。已在 4K 下用 2x 帧生成实际游玩。 |

在别的游戏里试过？欢迎[提 issue](https://github.com/JeanueOW/reflex2warp/issues) 说一下结果，不能用也请说。

## 排错

| 面板里看到 | 意思 |
|---|---|
| `creating Frame Warp failed: 0xBAD00004 feature not found` | NGX 没找到 `nvngx_latewarp.dll`：放到 DLSS folder 那一行显示的目录，重启游戏 |
| `waiting for the game's first DLSS frame` | 还没看到 DLSS 运行：确认 DLSS 已开；NGX hooked 应为 yes |
| `DLSS Frame Generation is on: Frame Warp pauses` | Advanced → Frame generation and artefacts 里的 Warp with DLSS Frame Generation on 关着：打开它，或者关掉帧生成 |
| `DLSS Frame Generation: waiting for stable frame markers` | 帧生成开着，但还没法按游戏的 Reflex 标记把它的 Present 分组；一般几秒内就会稳定。一直这样的话请提 issue，附上 `ReShade.log` 里 `frame generation:` 开头的行 |
| `Last second` 和 `Last active second` | 游戏帧内模式按秒显示 Warp 和 HUD 分离比例。**Status** 显示与相机匹配的帧组数。可在 `ReShade.log` 搜索 `FG timing:` 和 `FG UI inputs:` 查看跳过补偿的原因和 UI 采集情况。 |
| `Frames warped` | 两种模式都按成功提交且有有效 Warp 视角的画面累计，包含生成帧。同一张画面重复刷新只计一次，暂停和切换模式会保留累计值。如果打开面板会暂停捕获，先关面板转动镜头，再打开对比。开启帧生成后计数不变时，可在 `ReShade.log` 查看 `FG depth:` 和 `FG timing:`。 |
| `HUD: waiting for a mask` | **独立呈现**正在等待 HUD 数据，重复刷新时会保持当前画面不动。如果持续出现，请检查 **Advanced → HUD and weapon** 中的两个 HUD 来源是否都已开启，并在 `ReShade.log` 中搜索 `FG HUD:`。 |
| `mouse helper ... is not running` | 在 **Status** 的 **Mouse input** 一行查看启动错误或退出码，在 `ReShade.log` 搜索 `mouse helper` 可以看到找过哪些目录。`reflex2warp_input.exe` 要放在插件旁边，也要确认没有被安全软件拦截。装了 REFramework 的游戏（RE 引擎）里，Windows 会把游戏的 DLL 记成 `_storage_` 里的副本，插件会到自己真正所在的目录去找，所以两个文件都放在游戏目录就行。显示 `running (Raw Input)` 后，移动鼠标时 *Motion events* 应持续增加。如果显示 `exited (code 0x…)`，请提 issue，附上 `ReShade.log` 里含 `mouse helper` 的行 |
| `finding the native command list behind ReShade's proxy failed` | ReShade 版本不对，换最新的完整插件版 |
| `RTSS is not supported with Own presentation` | **独立呈现（Own presentation）不支持 RTSS / MSI Afterburner 监控叠加层。** 使用前请关闭 RTSS，或将游戏加入 RTSS 排除列表并重启游戏。检测到 RTSS 时，插件会自动切换到游戏帧内模式，并保留已保存的偏好。 |
| `Own presentation: not shown (...)` | 括号里是原因；`the overlay cannot present the ... colour space` 之类说明覆盖层建不起来，可以先切回 In the game's frames |
| `Distinct pictures used` 显示黄色 | 对照源画面率（含帧生成）与实际提交率中较低的一个。如果长期明显低于该值，覆盖层可能没能及时换上游戏的新帧。请提 issue，附上面板 Status 和 `ReShade.log` 里包含 `own presentation:` 的行。 |
| 用手柄时仍显示 `last warp followed the mouse` | 检查 **Between frames, follow the game's camera** 是否开启，保持鼠标静止，再看日志 `capture:` 行的 `camera:` 是否匹配这一帧。 |

更多信息在游戏目录的 `ReShade.log`，搜 `Reflex2Warp:`（覆盖层创建、Streamline 标签、F10 追踪都在里面）。

## 编译

需要 Visual Studio 2022（或 Build Tools）的"使用 C++ 的桌面开发"和"适用于 Windows 的 C++ CMake 工具"，以及 Git。

```bat
git clone https://github.com/JeanueOW/reflex2warp.git
cd reflex2warp
build.bat
```

第一次编译会把 MinHook 和 NGX SDK 头文件（从 NVIDIA 公开的 Streamline 仓库）拉取到 `deps\`，输出在 `bin\`；`build.bat <目录>` 输出到别的目录（比如游戏目录）。
`build.bat --check` 还会编译并运行 `tools\` 里开发用的检查程序（需要 D3D12 显卡）：
`check_shaders.cpp` 编译插件的着色器，并在本机 GPU 上创建根签名和管线状态；`check_frame_generation.cpp` 检查帧生成的 Present 怎么分组、呈现线程按什么顺序显示；
`check_composite.cpp` 在合成的 D3D12 纹理上跑一遍抓帧和合成。

## 第三方代码与许可证

本项目用 [MIT 许可证](LICENSE)。第三方代码各自的许可证全文见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

- ReShade 插件头文件（`third_party/reshade`，BSD-3-Clause）、Dear ImGui 头文件（`third_party/imgui`，MIT），附各自的许可证文件。
- MinHook（BSD-2-Clause），编译时拉取到 `deps/minhook`，静态链接进插件。
- NGX SDK 头文件（NVIDIA 的许可），编译时从 NVIDIA 的公开 Streamline 仓库拉取，不在本仓库里。
- 固定相机矩阵、镜像补边和第三人称环绕伪影的处理思路参考了 [tomk134](https://github.com/tomk134) 公开的 Reflex 2 Frame Warp 技术笔记。
- 分轴匹配鼠标响应延迟、通过相机变换矩阵核对生成帧数量的思路参考了 mavismmg 的 [MFG Unlock 1.13.0](https://github.com/mavismmg/MFGAdaUnlock-RenoDx/releases/tag/1.13.0)。
- Latewarp（NGX 功能 15）的调用方式参考了 chasmlol 的 [Warp Lab](https://github.com/chasmlol/reflex2-warp-lab)（MIT）。
- 真实帧的鼠标基准、同组画面的输入时序、GPU 执行前同步更新视角、HUD 合成、第一人称近处遮罩和边缘补图参考了 chasmlol 的 [reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade)（MIT）。进程内鼠标转发与 HWND 呈现也参考了该项目。
- HUD 捕获和独立呈现覆盖层的思路参考了 xPoiler 的 [Reshade-Asynchronous-Reprojection](https://github.com/xPoiler/Reshade-Asynchronous-Reprojection)（GPL-3.0），只借鉴思路，没有复制代码。
- 本仓库和 release 都不包含 NVIDIA 的运行时文件。本项目与 NVIDIA、Capcom 无关。
