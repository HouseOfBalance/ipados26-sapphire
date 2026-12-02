# HANDOFF TOÀN DIỆN — `ipados26-sapphire` (iPadOS 26.1 trên Xiaomi Redmi Note 13 4G)

> **Cập nhật:** 2026-12-02 (sau Boot #37 / `v22`)  
> **Repository:** `/data/user/0/ai.antigem/files/home/projects/ipados26-sapphire`  
> **GitHub / Branch:** `HouseOfBalance/ipados26-sapphire` — nhánh `ipados-26`  
> **HEAD đã đồng bộ `origin/ipados-26`:** `bd5d5cf`  
> **Mục tiêu tài liệu:** Một AI agent mới chỉ cần đọc duy nhất file `handoff.md` này là hiểu trọn vẹn kiến trúc, cách build kernel/userland/boot `.img`, cơ chế nạp nhanh `SPHIPAQ1` inbox, cách kéo log `SWEETLOG`, toàn bộ danh sách driver hiện có, và các lỗi/hạng mục còn lại.

---

## 1. TỔNG QUAN PHẦN CỨNG & MÔI TRƯỜNG

- **Thiết bị đích:** Xiaomi Redmi Note 13 4G (`sapphire`, Qualcomm Snapdragon 685 / `SM6225Pro`, RAM 6 GiB LPDDR4X, lưu trữ UFS).
- **CPU:** 4× Gold Kryo 265 (Cortex-A73 @ 2803 MHz, hỗ trợ trang **16 KiB** `TGran16` — XNU chạy trên 4 lõi Gold với `cpus=4`) + 4× Silver Kryo 265 (Cortex-A53 @ 1900 MHz, không có `TGran16` khi chạy kernel 16K). Kiến trúc **ARMv8.0-A thuần** (không có phần cứng PAC, BTI, LSE atomics, FEAT_FP16, DotProd, FCMA, FHM).
- **GPU:** Qualcomm **Adreno 610 v2** (`chip_id = 0x06010001`, 128 KiB on-chip GMEM tại `0x100000`, 1 CCU / 1 SP). Chạy Metal thật qua `HakiosMetal.bundle`.
- **Màn hình & Cảm ứng:** AMOLED `1080×2400` @ `120 Hz` (`DSI0`, điều khiển độ sáng DCS `0x51`, framebuffer bootloader tại `0x5c000000`, stride `4320`), cảm ứng FocalTech (`sweettouch_rx=8640 sweettouch_ry=9600`).
- **Hệ điều hành đích:** iPadOS **26.1** (build `23B85`, cấu hình máy `iPad11,6` / `J171aAP`), nhân **XNU `12377.41.6`** (Darwin `25.1.0`), hệ thống file HFS+ trên phân vùng riêng `iosroot` (`/dev/block/sda18`, LUN 0, ~26 GiB) — **dual-boot không đụng vào Android**.
- **Môi trường phát triển:** Termux/AntiGem chạy ngay trên chính máy Android đã root (`su`, slot Android hiện tại `_b`), build kernel & userland bằng **GitHub Actions CI** (macOS arm64 + Xcode SDK) thông qua `gh` CLI, đóng gói `boot.img` v4 trực tiếp trên máy bằng bộ công cụ ở `/data/user/0/ai.antigem/files/home/.local/sapphire-bin/`, và boot thử từ máy tính/thiết bị thứ 2 qua `fastboot boot`.

---

## 2. QUY TẮC AN TOÀN BẮT BUỘC (KHÔNG ĐƯỢC VI PHẠM)

1. **TUYỆT ĐỐI KHÔNG dùng `fastboot flash boot`** — chỉ dùng **`fastboot boot <file>.img`** (boot tạm trên RAM) để không làm hỏng Android.
2. **KHÔNG động vào** các phân vùng hệ thống Android: slot `_b`, `persist`, `modemst1`, `modemst2`, `fsg`, `fsc`, `boot_a`/`boot_b`.
3. **Không tự ý chạy `fastboot`, `reboot`, hay bật LED phần cứng trực tiếp trên máy Android** nếu người dùng không yêu cầu.
4. **Không tự ý cài gói hệ thống (`pkg`, `apt`)** khi chưa giải thích rõ và được người dùng đồng ý.
5. **Chỉ ghi `SPHIPAQ1` inbox vào đúng block 4 KiB `6781696` của `/dev/block/sda18`** (offset byte `6781696 * 4096 = 27777826816`):
   - Luôn đọc kiểm tra 8 byte đầu đúng magic `SPHIPAQ1` **trước khi ghi**.
   - Giới hạn cứng: **tối đa 15 entries** và **tối đa 16 MiB** (`16 * 1024 * 1024` bytes).
   - Sau khi ghi (`fsync`), luôn đọc lại đúng kích thước vừa ghi và đối chiếu **khớp 100% SHA-256**.
6. **Không bao giờ để `devices/sapphire/metal.args` nhỏ hơn `1548` byte** (giữ comment để khi ghi đè file cũ không sót token rác).
7. **Mọi binary `arm64e` trước khi nạp lên máy PHẢI kiểm tra bằng `tools/ipados26_depac.py --audit` với kết quả `0 unrewritten PAC (FATAL)`** (nếu còn 1 lệnh PAC chưa rewrite, CPU ARMv8.0 sẽ dính SIGILL/crash ngay).
8. **Trên Termux khi gọi Python bằng `su`:** `/bin/which` không tồn tại; luôn dùng `PY=$(command -v python3)` và truyền `LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-/data/user/0/ai.antigem/files/usr/lib}"`.
9. **Thư mục `logs/` nằm trong `.gitignore`** (tránh lộ SSID Wi-Fi/ID máy lên GitHub) — không `git add -f` log trừ khi người dùng yêu cầu rõ.

---

## 3. KIẾN TRÚC & TOÀN BỘ CƠ CHẾ HOẠT ĐỘNG

### 3.1. Chuỗi khởi động (Boot Chain)

```text
Qualcomm ABL (fastboot boot <img.img>, Android boot.img header v4)
  └─► shim/ (Image ARM64 freestanding, chạy khi MMU tắt)
        ├─ Kiểm tra sweet_splash=0 trong payload cmdline (nếu thiếu sẽ chạy splash.c!)
        ├─ Kiểm tra TGran16: nếu đang ở lõi Silver (A53) → PSCI CPU_ON chuyển sang Gold 0x100
        ├─ Tìm payload "SWEETXNU" gắn ở ranh giới 4K ngay sau _end của shim
        ├─ Copy các segment XNU vào phys_base=0x140000000, chép ADT + boot_args (608 B cmdline)
        └─► Nhảy vào entry_va của XNU 12377.41.6 (x0 = boot_args_pa)
              ├─ Khởi tạo pmap/VM (16K page, 4× Gold CPUs, SGI1, GIC SPI, vtimer)
              ├─ Khởi tạo driver IOKit & BSD: AppleCLCD (120 Hz), SweetSurface, SapphireGPU (sau gpu_delay=2s),
              │   SweetUFS (iosroot HFS+ RW), SWEETLOG (ring 4 MiB cuối sda18), SweetHID, SweetBattery,
              │   SweetKeys, SweetBT, SweetUSB, SweetTorch, SweetCpufreq (2803/1900 MHz), SapphireWLAN
              ├─ bsdinit_task() gọi sweet_stage_inbox() (khi có boot-arg sweet_stage=1):
              │   └─ Đọc SPHIPAQ1 tại block 6781696 của sda18, ghi đè tối đa 15 file "@/abs/path" vào rootfs RW
              └─► Chạy /sbin/launchd
                    ├─ dirs_cleaner chạy lúc early boot → XÓA SẠCH /private/var/tmp/* !
                    ├─ Daemons: sapphire-toolsd, thermald, btshim, rtcd, vibd, sapphire-gpsd, wifid, ...
                    ├─ backboardd mở SapphireGPU → tải HakiosMetal.bundle → vẽ logo Apple → composite 120 Hz
                    └─ SpringBoard nạp inject_sb.dylib (DYLD) → vá UI/CC/Wallpaper/Torch → mở Home Screen (~80s)
```

### 3.2. Bản đồ bộ nhớ & Cơ chế `gpu_pool=1` (Write-Combined Normal Non-Cacheable)

Đây là cơ chế tối ưu FPS cốt lõi nhất và cũng dễ nhầm nhất — **bắt buộc phải hiểu đủ 3 lớp liên kết với nhau**:

1. **Bản đồ RAM vật lý của Sapphire (đã xác thực từ `/proc/iomem`):**
   - `0x40000000 – 0x0ffbfffff`: các vùng RAM Android + firmware carve-out (`0x5c000000` là framebuffer `cont_splash_region`, `0xe6800000–0xffbfffff` reserved).
   - **`0x100000000 – 0x13fffffff` (1 GiB sạch hoàn toàn):** KHÔNG bị firmware đặt trước và nằm DƯỚI RAM của XNU → dùng làm **`GPOOL_PA` (`gpu_pool=1`)** cho toàn bộ buffer GPU (`GEM_NEW`).
   - **`0x140000000 – 0x1bfffffff`:** RAM chính của XNU (`tools/ipados26_mkadt.py --highmem`: `HIGH_PHYS_BASE = 0x140000000`).
2. **Lớp 1 — Kernel `pmap.c` ([zz-0106-ipados26-xnu12377-api-compat.patch](xnu/patches-ipados26/zz-0106-ipados26-xnu12377-api-compat.patch)):**
   - Trong `MAIR_EL1` của kernel: Slot `0` = `0xFF` (Normal WB), **Slot `1` (`CACHE_ATTRINDX_WRITECOMB`) = `0x44` (Normal Non-Cacheable — cho phép ghi lệch align như `stur q0, [x0, #0xc]`)**, Slot `3` (`VM_WIMG_IO`) = `0x00` (Device-nGnRnE — **cấm lệch align → SIGBUS**), Slot `7` = `0x0C` (Device-GRE — **cấm lệch align → SIGBUS**).
   - `pmap_map_bd_with_options()` và `wimg_to_pte()` đã mở rộng điều kiện `VM_WIMG_WCOMB` thành:
     `is_dram_addr(pa) || (pa >= 0x40000000ULL && pa < 0x140000000ULL)`
     để dải GPU pool `0x100000000..0x13fffffff` dùng đúng **Slot 1 (`0x44` Normal NC)** thay vì rơi sang Device-GRE.
3. **Lớp 2 — Quirk `IOUserClient::mapClientMemory64` & `hakios-metal/src/iokit_transport.cpp`:**
   - Trong XNU, `IOUserClient::mapClientMemory64` có lệnh `bfxil w3, w21, #0, #12` — **ghi đè 12 bit thấp (bao gồm `kIOMapCacheMask = 0x700`)** của `*options` từ `clientMemoryForType()` bằng `options` do userspace truyền vào `IOConnectMapMemory64`!
   - Vì vậy cả Mesa (`userland/mesa/sapphire-drm/redwood_drm.c`) và `HakiosMetal` (`hakios-metal/src/iokit_transport.cpp`) đều **hỏi `GET_PARAM 0x1000`** (`gpool_enabled()`):
     - Nếu `gpu_pool=1` và handle là **GEM buffer thường** → truyền `kIOMapAnywhere | kIOMapWriteCombineCache` (map Normal NC `0x44`, **0 cache flush**, CPU ghi xong `dsb` là GPU thấy ngay).
     - Nếu handle là **IOSurface** (`kHakiosSurface = 0x7e`) hoặc `gpu_pool=0` → truyền `kIOMapAnywhere` (bộ nhớ kernel cacheable bình thường, không bị alias WC).
4. **Lớp 3 — Kernel `SapphireGpu.cpp` (`zz-0102` + `zz-0112`):**
   - Ánh xạ sẵn `gpool_kva` 1 GiB WC liên tục trong kernel để `bzero` không cần `pmap_enter/remove` hay TLB shootdown IPI, bỏ `bzero` khi cờ `MSM_BO_NOZERO` (`kBoNoZero`) được bật.
   - `SapphireGPUClient::place()` tính thẳng `pa = b->pa + (p << 12)` cho pooled BO thay vì gọi `getPhysicalSegment()` mỗi trang 4 KiB.

### 3.3. Pipeline đồ họa Metal (`CoreAnimation` → `HakiosMetal` → Adreno 610)

```text
CoreAnimation / QuartzCore (backboardd)
  └─► HakiosMetal.bundle (userland/src/HakiosMetalCA.m + hakios-metal/ + Mesa NIR/ir3)
        ├─ Đọc cấu hình: /redwood/etc/metal.args (ưu tiên 1) + /var/tmp/metal.args + kern.bootargs
        │   └─ Mặc định Sapphire: metal_defer=1 metal_gmem=0 metal_noubwc=1 metal_fps=1
        ├─ Biên dịch shader: Apple AIR 2.8 bitcode → Mesa NIR (userland/mesa/air/) → Freedreno ir3 → mã máy Adreno 610
        │   ├─ Cache đĩa bền vững: /private/var/db/hakios-metal-cache (seed: /redwood/share/hakios-metal-cache)
        │   └─ Uber-shader specialization: bảng C zero-alloc 256-slot + MRU + _specLock riêng (HakiosMetalCA.m)
        ├─ Ghi lệnh PM4 deferred trên worker thread (metal_defer=1), không cấp phát heap trên draw hot-path:
        │   ├─ BO recycle pool: tối đa 128 entries / 24 MiB mỗi BO / 96 MiB tổng (tái dùng được RT 10–20 MiB)
        │   ├─ Queue buffer pool: 64 MiB + kBoNoZero cho command stream BO
        │   └─ Cache trực tiếp raw C pointers trên encoder (bỏ ~15–25 objc_msgSend + strstr mỗi draw)
        └─► IOConnectCallStructMethod / IOConnectMapMemory64 → SapphireGPU (IOKit)
              ├─ Clock GPU: GPLL0/1 = 600 MHz (gpu_div=1) hoặc gpu_cc_pll0 = 785 MHz (gpu_mhz=785)
              ├─ SMMU CB0 ánh xạ IOVA 4K cho từng BO (identity cho pool + 0x5c000000 framebuffer)
              └─ Swap ra SweetSurface / AppleCLCD → MDP VIG0 scanout 1080×2400 @ 120 Hz
```

### 3.4. Tương thích ARMv8.0-A (De-PAC + Giả lập lệnh trong `sleh.c`)

- Mọi binary userland được biên dịch bằng Xcode SDK ở kiến trúc `arm64e` để khớp dyld shared cache của iPadOS 26.1, sau đó chạy qua **`tools/ipados26_depac.py`**:
  - Rewrite toàn bộ lệnh PAC không phải NOP thành tương đương ARMv8.0 an toàn; giữ nguyên các hint NOP của ARMv8.0 (`pac_hint_nop`).
  - Lệnh `lse_atomic` và `feat_fp16` được để lại vì kernel xử lý qua bẫy undefined instruction trong `osfmk/arm64/sleh.c`.
- Trong kernel (`zz-0104`, `zz-0105`, `zz-0108`): `sleh.c` giả lập đầy đủ **LSE atomics**, **ARMv8.2 FEAT_FP16** (cần cho RenderBox/CoreUI), **RDM**, **DotProd**, **FCMA**, **FHM**.

### 3.5. Cơ chế nạp nhanh userland `SPHIPAQ1` Inbox (`sweet_stage=1`) & Bẫy `dirs_cleaner`

- Thay vì flash lại phân vùng HFS+ 26 GiB (mất hàng chục phút), cuối `/dev/block/sda18` chừa sẵn 2 vùng đặc biệt:
  - **16 MiB `SPHIPAQ1` inbox** tại block 4K **`6781696`** (`lo = (part_size - 4100K - 16M) aligned 1M`).
  - **4100 KiB `SWEETLOG`** ở **1025 block 4K cuối cùng** của phân vùng (1 block header `SWEETLOG` + 4 MiB ring buffer).
- Khi boot với `sweet_stage=1`, hàm `sweet_stage_inbox()` (`bsd/dev/sweet_ufs.c`, patch `zz-0108`) chạy ngay trong `bsdinit_task()` **trước khi `launchd` khởi chạy**:
  - Đọc tối đa **15 entries** có tên dạng `@/đường/dẫn/tuyệt/đối` và ghi trực tiếp vào rootfs HFS+ RW bằng `vnode_open(..., O_CREAT|O_TRUNC|FWRITE, 0755)`.
  - **CẢNH BÁO 1 (`mkdir`):** `vnode_open` **không tự `mkdir -p`** thư mục cha! Chỉ được stage vào các thư mục đã tồn tại trên `iosroot` (ví dụ `/System/Library/Extensions/HakiosMetal.bundle/`, `/redwood/bin/`, `/redwood/lib/`, `/redwood/etc/`, `/private/var/root/`, `/private/var/root/btfw/` — 2 thư mục `/private/var/root` và `/private/var/root/btfw` đã được `sapphire-toolsd` tạo sẵn từ trước).
  - **CẢNH BÁO 2 (`dirs_cleaner`):** Ngay đầu quá trình boot, daemon hệ thống `dirs_cleaner` **XÓA SẠCH `/private/var/tmp/*`**! Do đó **tuyệt đối không stage firmware BT hay `rtc_offset` vào `/private/var/tmp/`** — phải stage thẳng vào `/private/var/root/btfw/` và `/private/var/root/rtc_offset` (không bao giờ bị xóa).

### 3.6. Hệ thống Hook `SpringBoard` (`userland/src/inject_sb.c`)

- Được inject vào `SpringBoard` (và tiến trình hệ thống) để:
  - Bỏ qua Setup Assistant / Activation, giữ tương thích status bar (`_UIStatusBarVisualProvider_Split1125`), hiển thị % pin thật từ `SweetBattery`.
  - Vá Control Center trên ARMv8.0: gỡ yêu cầu `"arm64e"` (và gỡ `"camera-flash"` khi kernel có `kern.sweet_torch`) khỏi `CCSModuleMetadata` (nếu không gỡ, cả 53 module CC bị từ chối và CC trống trơn).
  - Bridge Đèn pin phần cứng: hook `AVFlashlight` & `SBUIFlashlightController` nối thẳng xuống sysctl `kern.sweet_torch` (tự động tắt an toàn nếu chạy trên kernel cũ không có sysctl này).
  - Chọn hình nền fallback từ `/System/Library/PrivateFrameworks/SpringBoardUIServices.framework/Full-Screen-Apps-Light.ca/assets/wallpaper.jpg`, cài display link 120 Hz, và chụp stack trace `tl: t <ms>` mỗi 10s nếu main queue bị block lúc boot.

---

## 4. DANH SÁCH ĐẦY ĐỦ CÁC DRIVER & DAEMON HIỆN CÓ

### 4.1. Bộ Patch Kernel XNU `12377.41.6` (`xnu/patches-ipados26/`)

| Patch / Script | Chức năng chính |
|---|---|
| `00..04*.sh` | Chuẩn bị CoreEntitlements, libpthread, BearSSL, HFS+, vá MIG cho Xcode 26 |
| `zz-0100-ipados26-xnu-12377-bringup.patch` | Bring-up nền tảng SWEET/Sapphire toàn bộ driver BSD/IOKit lên XNU 12377 |
| `zz-0101-ipados26-audit-fixes.patch` | Sửa lỗi audit bộ nhớ/splash/GPU/UFS ban đầu |
| `zz-0102-ipados26-gpu-display-opt.patch` | Persistent 1 GiB WC `gpool_kva`, `MSM_BO_NOZERO`, tối ưu `submitIt` stack buffer, `reap`/TLB flush gộp, display blend |
| `zz-0103-ipados26-cpufreq-tsens-ufs-touch.patch` | Điều chỉnh xung CPU (`kern.sweet_cpufreq`), cảm biến nhiệt TSENS (`kern.sweet_temp`), tối ưu UFS/Touch |
| `zz-0104-ipados26-armv82-fp16-rdm-emu.patch` | Giả lập lệnh ARMv8.2 FEAT_FP16 & RDM trong `sleh.c` |
| `zz-0105-ipados26-armv82-dotprod-fcma-fhm-emu.patch` | Giả lập lệnh ARMv8.2 DotProd, FCMA, FHM trong `sleh.c` |
| `zz-0106-ipados26-xnu12377-api-compat.patch` | Tương thích API XNU 12377 + **`pmap.c` WCOMB `[0x40000000, 0x140000000)` Normal NC** + `bzero.s` bỏ `dc zva` |
| `zz-0107-ipados26-iosurface-iomfb-abi.patch` | ABI tương thích `IOSurface` & `IOMobileFramebuffer` của iPadOS 26.1 |
| `zz-0108-ipados26-touch-sandbox-stage.patch` | **`sweet_stage_inbox()` (`SPHIPAQ1`)**, mở rộng quyền Sandbox, `SweetKeyStore` sel 31, bổ sung `sleh.c` |
| `zz-0109-ipados26-fb-wake-vsync-unnest-jetsam.patch` | Sửa wake/vsync IOMFB, DSC pmap unnest, jetsam pid 1, swizzle LA08 |
| `zz-0110-ipados26-hid-input-fixes.patch` | Vá IOHIDEventServiceQueue, ẩn FrameInfoNotify không hợp lệ, cải thiện độ chính xác chạm |
| `zz-0111-ipados26-touch-grip-quality.patch` | Chống chạm nhầm viền (grip/palm rejection), cổng pre-activate và chất lượng digitizer |
| `zz-0112-ipados26-torch-gpu-wifi-perf.patch` | **Driver đèn pin `bsd/dev/sweet_torch.c` (`kern.sweet_torch`)**, allowlist SPMI `0xC7`, fast-path `place()` cho GPU pool, `APPLE80211_IOC_COUNTRY_CODE` (`"US"`), giảm spam log Wi-Fi, log xung OPP ban đầu của `sweet_cpufreq` |

### 4.2. Ma trận Driver Phần cứng & Userland

| Phân hệ | Kernel Driver | Userland / Daemon / Tweak | Chi tiết phần cứng / Sysctl / Đường dẫn | Trạng thái hiện tại |
|---|---|---|---|---|
| **GPU & Metal** | `iokit/Kernel/arm/SapphireGpu.cpp` | `HakiosMetal.bundle` (`HakiosMetalCA.m` + `hakios-metal/` + Mesa NIR/ir3), `libredwood-gl/glload.dylib` | Adreno 610 v2 (`0x06010001`), 600 MHz (`gpu_div=1`) / 785 MHz (`gpu_mhz=785`), WC pool `0x100000000..0x13fffffff` (`gpu_pool=1`), `/redwood/etc/metal.args` | **Hoạt động tốt** (`v21b` 600 MHz vào Home ~10 FPS; `v22-785mhz` + `gpu_pool=1` lock 785 MHz & vẽ Apple logo 10.7 ms / `clean 2 us`, 0 SIGBUS — cần chờ đủ ~95s để đo FPS trên Home) |
| **Hiển thị & Đèn nền** | `SweetFramebuffer.cpp`, `SweetSurface.cpp` | `SapphireBrightness.dylib`, `SapphireDisplayLink.dylib` | `AppleCLCD` `1080×2400 @ 120 Hz`, MDP VIG0 `0x5c000000`, DCS `0x51` | **Hoạt động tốt** (120 Hz TE ổn định) |
| **Cảm ứng & Phím cứng** | `sweet_touch.c`, `sweet_keys.c`, `SweetHID.cpp`, `IOHIDEvent*.cpp` | `bbpatch` (trong `backboardd`), `SapphireButtonRegenerator.dylib` | FocalTech (`8640×9600`), PM6125 PON (`apid=142`) & GPIO4 (`apid=152`, `subtype=0x10`), grip rejection | **Hoạt động tốt** |
| **Lưu trữ & Log/Stage** | `sweet_ufs.c`, `sweet_slot.c`, HFS+ (`03-stage-hfs`) | `sapphire-inboxcat` | UFS LUN 0 `iosroot` RW (`sda18`), `SPHIPAQ1` block `6781696`, `SWEETLOG` 1025 block cuối | **Hoạt động tốt** |
| **CPUFreq & Nhiệt độ** | `sweet_cpufreq.c`, `sweet_rpmh.c`, TSENS (`zz-0103`) | `/redwood/bin/thermald` (`userland/thermal/thermald.c`) | Gold `2803 MHz` (state 8) / Silver `1900 MHz` (state 6); ngưỡng `thermald`: 77/81/85°C Tj (offset 33°C) hoặc 44/48/52°C pin/vỏ; giữ 120 Hz ở Fair, 90 Hz ở Serious | **Hoạt động tốt** |
| **Pin & Sạc** | `SweetBattery.cpp`, `sweet_spmi.c` | `inject_sb.c` (status bar % pin & vòng sạc lockscreen) | PM6150/PM7250B QG SDAM + SPMI observer `0x50010000` | **Hoạt động tốt** (đọc đúng % pin, mV, mA, trạng thái sạc) |
| **Đèn pin sau (Torch)** | **`bsd/dev/sweet_torch.c`**, `sweet_spmi.c` (allowlist SID 0 `0xC7`) | `inject_sb.c` (`AVFlashlight` & `SBUIFlashlightController`) | PM6125 SID 0 GPIO8 (`0xC700`, VIN1, drive 2) = `flash_en`; TLMM WEST GPIO93 (`0x0055D000`) luôn LOW (`<1, 0>` chế độ torch, không kích strobe); `kern.sweet_torch` (`0..4`), tự ngắt sau 300s | **Đã cài hook sạch ở Boot #37** (`AVFlashlight` + `SBUIFlashlightController` + gỡ cap CC); **chưa test bật thực tế trên màn hình chính** |
| **Bluetooth** | `sweet_bt.c` (`/dev/qcabt`, QUP SE3 UART) | `/redwood/bin/btshim`, `btbridge.dylib`, `SapphireBTCapability.dylib` | WCN3988 (`soc_id 0x40020150`), firmware `/private/var/root/btfw/{apbtfw11.tlv,apnv11.bin}`, settle `25s` | **Chip lên sạch (`HCI_Reset` + `EDL_PATCH_VER_REQ` OK)** và firmware đã stage bền vững vào `/private/var/root/btfw/`; **cần kiểm tra ghép nối thực tế trên `v22`** |
| **Đồng hồ thực (RTC)** | `sweet_spmi.c` (PMIC RTC), `SweetPlatformExpert` (`IORTC`) | `/redwood/bin/rtcd`, `sapphire-toolsd` | Offset lưu bền vững ở `/private/var/root/rtc_offset` (`now - /sys/class/rtc/rtc0/since_epoch`) | **Hoạt động tốt** (Boot #34–37 đã đồng bộ chính xác giờ thực `2026-12-02`) |
| **Rung (Haptics)** | `sweet_vibrate.c` | `/redwood/bin/vibd`, `SapphireHaptics.dylib` | PM7250B LDO vibrator SPMI SID 3 `0x5300` (3000 mV), `kern.sweet_vibrate[_pattern]`, settle `20s` | **Đã build & stage** (cần test cảm nhận rung trên `v22`) |
| **Wi-Fi** | `SapphireWLAN.cpp`, `sapphire_wlan.c`, `sapphire_sta.c`, `sapphire_apple80211.c`, `sapphire_net.c` | `wifid` (hệ thống) | Giao diện `en0`, `wifi=1`, `COUNTRY_CODE = "US"`, giới hạn spam log `EOPNOTSUPP` | **Cơ bản chạy, còn vài ioctl iPadOS 26 chưa hỗ trợ** (`sets 481/485`, `gets 103/254` khi chưa kết nối) |
| **Âm thanh (Audio)** | `sweet_audio_ctl.c`, `sweet_audio_dev.c`, `sweet_gpr_dev.c` | `RedwoodAudio.driver`, `arplay` | CoreAudio HAL driver | **Driver load sạch** (một số selector HAL tùy chọn của iOS 26 trả không hỗ trợ là bình thường; cần test phát loa thực tế) |
| **Mạng USB (SSH/Debug)** | `sweet_usb.c` | — | DWC3 USB (`sweetusb=2`), `ue0` IP `192.168.7.2/24` | **Hoạt động tốt** |
| **Bảo mật / AMFI / KeyStore** | `SweetAMFIService.cpp`, `sweet_amfi.c`, `SweetEntitlements.cpp`, `SweetKeyStore.cpp` | `libsapphire-bdsandbox.dylib` | Built-in AMFI XML entitlements, permissive Sandbox, AKS system bag | **Hoạt động tốt** |
| **Ảnh HEIF & Tiện ích** | — | `SapphireHEIF.dylib`, `sapphire-toolsd`, `SapphireTools.app`, `SapphireSafari.dylib` | Giải mã HEIF bằng `libheif`/`libde265` arm64e | **Hoạt động tốt** |
| **Modem / Camera / Sinh trắc / GPS / Cảm biến** | `TopazModem.cpp`, `sweet_pdp.c`, `sweet_qmi_dev.c`, `sweet_cam.c`, `sweet_qsee_ctl.c`, `SweetQsee.cpp` | `camd`, `fpd`, `faced`, `sapphire-gpsd`, `sensord`, `SapphireNoCamera/Biometry/FaceID/Fingerprint.dylib` | Hiện `modem=0`; cảm biến `gyro` chưa có (`none`) | **Stub / Chưa hoàn thiện thực tế** (GPS daemon đã stage nhưng chưa test ngoài trời; camera/modem/vân tay đang tắt/stub) |

---

## 5. HƯỚNG DẪN TỪNG BƯỚC: BUILD, AUDIT, STAGE & TẠO BOOT IMAGE

### 5.1. Đường dẫn quan trọng trên máy

| Đường dẫn | Mô tả |
|---|---|
| `/data/user/0/ai.antigem/files/home/projects/ipados26-sapphire` | Repo git chính (nhánh `ipados-26`) |
| `/data/user/0/ai.antigem/files/home/.local/sapphire-bin/` | Toolchain đóng gói boot trên Termux (`aarch64-linux-gnu-gcc` bọc `clang`, `nm`, `objcopy`, `readelf`, `cpio`, `mkbootimg`) |
| `/data/user/0/ai.antigem/files/home/work/gpu-fw/` | Firmware Adreno 610: `a630_sqe.fw`, `a610_zap.mdt`, `a610_zap.b02` |
| `/data/user/0/ai.antigem/files/home/work/btfw/` | Bản sao sạch firmware BT từ `/vendor/bt_firmware/image/`: `apbtfw11.tlv`, `apnv11.bin` |
| `research/ipsw-ipados26/j171aap.adt` | Apple DeviceTree gốc của iPad11,6 iPadOS 26.1 (đầu vào cho `ipados26_mkadt.py`) |
| `/data/user/0/ai.antigem/files/home/work/ci-<RUN_ID>/` | Thư mục tải artifact từ GitHub Actions CI |
| `/sdcard/Download/` | Nơi xuất ảnh `.img` sẵn sàng copy ra máy tính để `fastboot boot` và lưu log |

### 5.2. Chạy unit test cục bộ trước khi push

```bash
cd /data/user/0/ai.antigem/files/home/projects/ipados26-sapphire

# 1. Test patchset XNU (kiểm tra hunk sạch & sleh.c)
python3 -m unittest -v -k test_all_zz_patches_have_valid_hunks_and_clean_sleh tests/run_unit_tests.py

# 2. Test C++ hakios-metal (179 unit tests, 0 warning)
clang++ -std=c++17 -O2 -Wall -Wextra -Werror -Ihakios-metal/include \
  hakios-metal/src/{a6xx,command,compiler,gpu,pm4,render,texture}.cpp \
  hakios-metal/tests/{test_main,a6xx_test,command_test,pm4_test,render_test,texture_test}.cpp \
  -o /tmp/hakios_metal_tests && /tmp/hakios_metal_tests

# 3. Kiểm tra cú pháp boot script
bash -n tools/ipados26-boot.sh
```
*(Lưu ý: khi chạy toàn bộ `tests/run_unit_tests.py` trên Android Termux, 16/17 test pass — chỉ `test_diskarbitrationd_disable_and_cryptex_mirror` lỗi do Python Android không có `os.link`; trên macOS CI pass 17/17.)*

### 5.3. Build Userland & Kernel trên GitHub Actions CI

- **Userland CI (`.github/workflows/userland-ipados26.yml`, mất ~1.5–3 phút):** tự chạy khi push thay đổi trong `hakios-metal/**`, `userland/**`, `metal/**`, `devices/**`.
- **Kernel XNU CI (`.github/workflows/xnu-ipados26.yml`, mất ~18–23 phút với ccache):** tự chạy khi push thay đổi trong `xnu/patches-ipados26/**`.

```bash
cd /data/user/0/ai.antigem/files/home/projects/ipados26-sapphire
git push origin ipados-26

# Xem Run ID và theo dõi:
gh run list --branch ipados-26 --limit 6
gh run watch <RUN_ID> --exit-status

# Tải artifact Userland + BẮT BUỘC audit De-PAC (phải 0 FATAL):
mkdir -p ~/work/ci-<USERLAND_RUN_ID>
gh run download <USERLAND_RUN_ID> -D ~/work/ci-<USERLAND_RUN_ID>
python3 tools/ipados26_depac.py --audit ~/work/ci-<USERLAND_RUN_ID>/userland-ipados26-binaries

# Tải artifact Kernel XNU + kiểm tra SHA256SUMS:
mkdir -p ~/work/ci-<XNU_RUN_ID>
gh run download <XNU_RUN_ID> -D ~/work/ci-<XNU_RUN_ID>
(cd ~/work/ci-<XNU_RUN_ID>/ipados26-xnu-kernel && sha256sum -c SHA256SUMS)
```

### 5.4. Đóng gói & Stage `SPHIPAQ1` Inbox (15 entries) lên `/dev/block/sda18`

Định dạng header 4 KiB của `SPHIPAQ1`:
- Offset `0`: `<8sIIQ` = `(b"SPHIPAQ1", version=1, count<=15, reserved=0)`
- Offset `24 + 256*i` (mỗi entry 256 byte): `<QQ32sQ192s` = `(data_offset, data_len, sha256_32bytes, flags=0, utf8_path_starting_with_@_slash)`
- Dữ liệu từng file được đệm tròn bội số `4096` byte bắt đầu từ offset `4096`.

**15 entries chuẩn hiện đang dùng** (xem script mẫu `stage_boot34.py`):
1. `@/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal`
2. `@/redwood/etc/metal.args` *(assert >= 1548 B)*
3. `@/redwood/lib/inject_sb.dylib`
4. `@/redwood/lib/SapphireHEIF.dylib`
5. `@/redwood/lib/SapphireBrightness.dylib`
6. `@/redwood/lib/libredwood-glload.dylib`
7. `@/redwood/bin/sapphire-toolsd`
8. `@/redwood/bin/thermald`
9. `@/redwood/bin/sapphire-gpsd`
10. `@/redwood/bin/btshim`
11. `@/redwood/bin/vibd`
12. `@/redwood/bin/rtcd`
13. `@/private/var/root/btfw/apbtfw11.tlv` *(SHA-256 `c7c3d29d...`)*
14. `@/private/var/root/btfw/apnv11.bin` *(SHA-256 `e64d6a63...`)*
15. `@/private/var/root/rtc_offset` *(chuỗi ASCII `"<offset>\n"`, tính động: `$(date +%s) - $(cat /sys/class/rtc/rtc0/since_epoch)`)*

Lệnh ghi an toàn kèm kiểm tra `SPHIPAQ1` trước và đọc lại xác thực SHA-256 sau:
```bash
INBOX="$HOME/work/inbox_<RUN_ID>.bin"
EXPECTED_SHA=$(sha256sum "$INBOX" | awk '{print $1}')
INBOX_BYTES=$(stat -c %s "$INBOX")
PY=$(command -v python3)
LDPATH="${LD_LIBRARY_PATH:-/data/user/0/ai.antigem/files/usr/lib}"

su -c "LD_LIBRARY_PATH='$LDPATH' '$PY' -c \"
import hashlib, os
f = open('/dev/block/sda18', 'r+b')
f.seek(6781696 * 4096)
assert f.read(8) == b'SPHIPAQ1', 'BAD MAGIC!'
data = open('$INBOX', 'rb').read()
assert len(data) == $INBOX_BYTES and len(data) <= 16*1024*1024
f.seek(6781696 * 4096); f.write(data); f.flush(); os.fsync(f.fileno())
f.seek(6781696 * 4096)
got = hashlib.sha256(f.read($INBOX_BYTES)).hexdigest()
assert got == '$EXPECTED_SHA', f'MISMATCH: {got}'
print('EXACT SHA-256 MATCH VERIFIED:', got)
\""
```

### 5.5. Tạo Boot Image (`v22`) trực tiếp trên máy

`tools/ipados26-boot.sh` tự chạy 3 bước: `ipados26_mkadt.py --highmem` (nhúng firmware GPU) → `mkpayload.py` (giải chained fixups Mach-O, kiểm tra cmdline `<= 607` B) → `shim/build.sh` (biên dịch `shim`, gắn payload sau `_end`, đóng gói `boot.img` v4 bằng `mkbootimg`).

```bash
cd /data/user/0/ai.antigem/files/home/projects/ipados26-sapphire
export PATH="/data/user/0/ai.antigem/files/home/.local/sapphire-bin:$PATH"
KERN="$HOME/work/ci-46797630792/ipados26-xnu-kernel/kernel.development.sweet"
GPUFW="$HOME/work/gpu-fw"

# 1. Bản chuẩn 600 MHz + 1 GiB WC pool (cmdline 595/607 B):
bash tools/ipados26-boot.sh --gpu --gpu-delay 2 --gpu-fw "$GPUFW" \
  "$KERN" "$HOME/work/ipados26-boot-v22.img" "sweet_stage=1"

# 2. Bản turbo 785 MHz + 1 GiB WC pool (cmdline 607/607 B):
bash tools/ipados26-boot.sh --gpu --gpu-delay 2 --gpu-mhz 785 --gpu-fw "$GPUFW" \
  "$KERN" "$HOME/work/ipados26-boot-v22-785mhz.img" "sweet_stage=1"

# 3. Bản dự phòng tắt WC pool (600 MHz + gpu_pool=0):
bash tools/ipados26-boot.sh --gpu --gpu-delay 2 --no-gpu-pool --gpu-fw "$GPUFW" \
  "$KERN" "$HOME/work/ipados26-boot-v22-nopool.img" "sweet_stage=1"

# Copy ra /sdcard/Download/ đúng quyền media_rw:
su -c "cp '$HOME/work/ipados26-boot-v22.img' /sdcard/Download/ && \
       chown u0_a583:media_rw /sdcard/Download/ipados26-boot-v22.img && \
       chmod 660 /sdcard/Download/ipados26-boot-v22.img"
```

**Lưu ý khi boot từ máy tính:**
```bash
fastboot boot ipados26-boot-v22.img          # hoặc ipados26-boot-v22-785mhz.img
```
*(Sau khi logo Apple tắt, **chờ 80–100 giây** để `SpringBoard` khởi tạo xong và **không bấm nút nguồn** trong lúc chờ.)*

### 5.6. Kéo & giải mã log `SWEETLOG` sau mỗi lần boot

```bash
DEV="/dev/block/sda18"
BYTES=$(su -c "blockdev --getsize64 $DEV")
SKIP=$((BYTES / 4096 - 1025))
su -c "dd if=$DEV bs=4096 skip=$SKIP count=1025 2>/dev/null" > "$HOME/work/sweetlog_latest.raw"
python3 /data/user/0/ai.antigem/files/home/projects/ipados26-sapphire/tools/ipados26-klog.py \
  "$HOME/work/sweetlog_latest.raw" "$HOME/work/sweetlog_latest.txt"
```

---

## 6. TRẠNG THÁI ARTIFACT HIỆN TẠI (SẴN SÀNG DÙNG NGAY)

- **CI Runs mới nhất đã PASS:**
  - Kernel XNU `v22` (`e14c05a`): Run `46797630792` → `$HOME/work/ci-46797630792/ipados26-xnu-kernel/kernel.development.sweet` (`SHA256SUMS: OK`).
  - Userland (`bd5d5cf`): Run `46803470502` → `$HOME/work/ci-46803470502/userland-ipados26-binaries/` (**111/111 file, 0 PAC FATAL**).
- **`SPHIPAQ1` Inbox đang nằm trên `/dev/block/sda18` block `6781696`:**
  - `15` entries (`11,468,800` B), SHA-256 `a2cc5336e6b1007c96a2dcd8e639c39b159692dc5232482dfddde22607515168` (gồm `HakiosMetal` đã vá `kIOMapWriteCombineCache`, `inject_sb.dylib` có Torch, `thermald`, `btshim`, `vibd`, `rtcd`, firmware BT + `rtc_offset` trong `/private/var/root/`).
- **Ảnh boot trong `/sdcard/Download/`:**
  - `ipados26-boot-v22.img` (`595/607` B, 600 MHz + `gpu_pool=1`, SHA-256 `02aa009761933ba2859184320dd6dd5631a93044aac6ebd7c0e9ff013615b08d`) — **Khuyến nghị boot chính**.
  - `ipados26-boot-v22-785mhz.img` (`607/607` B, 785 MHz + `gpu_pool=1`, SHA-256 `135593b7f092339ed76be99fc5829aad897207aca150052f1455b1bc0f60a28f`) — **Bản turbo**.
  - `ipados26-boot-v21b-600mhz.img` (`595/607` B, 600 MHz + `gpu_pool=0`, SHA-256 `a54524aff52a632358739ecceebd6a5791f25a8c1d47d5fb993e17016a6f25c2`) — **Dự phòng đã xác nhận vào Home ~10 FPS** (không dùng 2 file `v21` / `v21-785mhz` cũ bị lỗi `pmap.c`).
- **Log đối chiếu đã lưu ở `logs/` và `/sdcard/Download/`:**
  - `sweetlog_boot35_v21b.txt` (`834 KB` — baseline `v21b` 600 MHz `gpu_pool=0` vào đủ Home).
  - `sweetlog_boot37_v22_785mhz.txt` (`170 KB` — `v22-785mhz` + `gpu_pool=1`, 0 crash, đã vẽ Apple logo 10.7 ms / `clean 2 us`, người dùng reboot ở giây 72 trước khi SpringBoard tải xong ở ~82s).

---

## 7. CÁC LỖI CÒN LẠI & HƯỚNG PHÁT TRIỂN TIẾP THEO

### 7.1. Cần test xác nhận ngay trên lần boot kế tiếp (`v22` / `v22-785mhz`)
1. **Đợi đủ ~95–100 giây sau logo Apple** trên `ipados26-boot-v22.img` hoặc `ipados26-boot-v22-785mhz.img` để vào màn hình chính và kéo log `SWEETLOG` đo FPS thực tế khi `gpu_pool=1` hoạt động đầy đủ (ở `v21b`, >60% frame time `1035 ms` vs `404 ms` vẫn là do `gpu_pool=0` cache flush — sang `v22` phần này về 0 nên dự kiến FPS tăng mạnh từ 10 FPS lên 20–40+ FPS).
2. **Kiểm tra thực tế các driver vừa thêm/sửa trên Home Screen:**
   - Đèn pin sau trong Control Center (`kern.sweet_torch` → PM6125 GPIO8 + TLMM GPIO93).
   - Bluetooth bật/quét/ghép nối (`btshim` + `/private/var/root/btfw/apbtfw11.tlv`).
   - Haptics/rung (`vibd`) và không còn bị `thermald` bóp xung sớm ở ~70°C Tj.

### 7.2. Các vấn đề / hạn chế kỹ thuật đã biết còn tồn tại
1. **Thời gian boot lạnh `SpringBoard` dài (~80–85 giây sau logo Apple):**
   - Trong log Boot #35 & #37: `0–20s` bị chặn ở `_BKSDisplayGetMainScreenInfo`, `25–80s` nạp wallpaper, `CFURLCopyResourcePropertiesForKeys`, `MediaControls` và các dịch vụ XPC nền. Cần profile chi tiết nếu muốn rút ngắn thời gian màn đen sau logo Apple.
2. **Quỹ độ dài `cmdline` cực sát (`607/607` byte trên `v22-785mhz`):**
   - XNU giới hạn cứng `BOOT_LINE_LENGTH = 608` (607 ký tự + NUL). Nếu sau này cần thêm boot-arg mới vào bản 785 MHz, cần lược bớt một cờ mặc định (ví dụ `keepsyms=1` hoặc gộp mặc định vào kernel) — **TUYỆT ĐỐI KHÔNG xóa `sweet_splash=0`** vì `shim/splash.c` sẽ tự bật nếu thiếu token này.
3. **Đồ họa & Hiệu năng còn dư địa tối ưu:**
   - `metal_gmem=0` đang tắt hoàn toàn tiled GMEM (vì A610 chỉ có 128 KiB GMEM); có thể nghiên cứu bật chọn lọc cho pass nhiều draw (`metal_gmem_draws=N`) sau khi đo benchmark `v22` `gpu_pool=1`.
   - Cần kiểm tra lại trên `v22` xem các lỗi thẩm mỹ cũ (hình nền gốc đôi khi thành màu xanh, hoặc hiệu ứng mở app / thanh dock kính mờ Liquid Glass) đã hết hoàn toàn chưa hay còn sót shader/blending đặc thù của iPadOS 26.1.
   - `backboardd` đôi khi mất 1 frame hoặc bị chặn nếu có nhiều shader mới lần đầu biên dịch (cold shader cache); sau vài lần mở Control Center/Dock/app, cache tại `/private/var/db/hakios-metal-cache` sẽ ấm lên.
4. **Wi-Fi (`SapphireWLAN` / `sapphire_apple80211.c`):**
   - `wifid` của iPadOS 26 gọi một số ioctl mới chưa được implement (`sets 481`, `sets 485` trả `EOPNOTSUPP`; `gets 103 CURRENT_NETWORK` & `gets 254 HW_SUPPORTED_CHANNELS` trả `error 6` khi chưa associate). Cần hoàn thiện thêm nếu kết nối Wi-Fi thực tế gặp trục trặc.
5. **Các daemon nền crash không gây chết máy:**
   - `chronod` (SIGABRT) và dịch vụ phân tích tin nhắn nền đôi khi crash lặp trong log do thiếu entitlement/framework đặc thù iPadOS 26 — không ảnh hưởng tới `SpringBoard`/`backboardd`, nhưng có thể tinh gọn/tắt để giảm tải CPU nền.
6. **Phần cứng chưa hỗ trợ / đang tắt:**
   - Cellular/Modem (`modem=0`), Camera live capture (`SapphireNoCamera.dylib`), Touch ID / Face ID thật (stub), Con quay hồi chuyển (`gyro -> none`), và bộ tăng tốc phần cứng video (`AppleM2ScalerCSCDriver -> none`).
