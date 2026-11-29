# Báo Cáo Bàn Giao Bring-Up & Debug Thực Tế (`ipados26-sapphire` — 2026-11-29)

Tài liệu này tổng hợp toàn bộ kết quả 6 vòng RAM-boot thực tế trên Xiaomi Redmi Note 13 4G (`sapphire` / SM6225Pro), các bản vá đã push lên nhánh `ipados-26`, trạng thái hiện tại trên phân vùng `iosroot` của máy vật lý, cùng **toàn bộ các lỗi vừa bắt được & các điểm nghi ngờ** để agent tiếp theo xử lý nối tiếp ngay lập tức.

---

## 1. Tóm tắt tiến độ 6 vòng RAM-boot thực tế

| Lần boot | Cấu hình chính | Kết quả thực tế & Phát hiện từ `SWEETLOG` |
|---|---|---|
| **#1** | `45s` CPU (`sweetmetal=0`) | Kernel XNU `12377.41.6` boot sạch, mount HFSX `iosroot` (24 GiB), chạy 292 tiến trình `arm64e` (0 panic, 0 `SIGILL`). Phát hiện lỗi cảm ứng FocalTech FT3519T (`fw=2c`) báo chạm ảo `(0,0)` + `report err=5`, sandbox thiếu `PRIV_DARKBOOT` (`1007`) & `PRIV_SKYWALK_*` (`12000..12099`), `cryptexd` crash lặp `sig 5`. |
| **#2** | `60s` GPU (`sweetmetal=2 sweettouch=0`) | `SapphireGpu` lên Adreno 610 (`0x06010001`), Zap shader (`PAS 13`), SMMU, biên dịch & link thành công toàn bộ shader AIR 2.8 của CoreAnimation / Liquid Glass. Bắt được crash chặn UI của `backboardd`: `-[HakiosMetalCommandBuffer setResponsibleTaskIDs:count:]: unrecognized selector`, kèm `IOSurface` FourCC `0x26424741` (`'&BGA'`) và `MTLPixelFormat 550`. |
| **#3** | `60s` GPU + `sweet_stage=1` (`--console`) | `sweet_stage_inbox` ghi thành công `HakiosMetal` mới vào VFS (`err=0`). `backboardd` hết crash, gửi 2 submission lên Adreno 610 (`SWEET FB: swap 1/2`, `1080x2400`, `0x26424741`). Cảm ứng FT3519T sạch 100% lỗi chạm ảo và `err=5`. |
| **#4 & #5** | `150s` & `300s` GPU (bỏ `--console`, patch `launchd.plist`) | Màn hình hiển thị logo Apple ổn định do `backboardd` vẽ bằng GPU; `cryptexd` đã tắt hẳn 100% (0 crash). Giải mã stack `SMP SpringBoard[28]` từ `dyld_shared_cache_arm64e.symbols` phát hiện luồng chính `SpringBoard` chưa bao giờ quay về `CFRunLoop` lần đầu suốt 300s do kẹt ở `-[MCProfileConnection checkIn]` (~125s) và livelock `-[_LSApplicationState isRestricted]` -> `___MCHasMigrated_block_invoke` + `clearAllValues` (>165s) vì `profiled` lỗi ở `AppleKeyStore sel 31 -> 0xe00002c7`. |
| **#6** | `120s` GPU + `inject_sb.dylib` mới (`sweet_stage=1`) | Nhờ ngắn mạch `MCProfileConnection` & `_LSApplicationState`, `SpringBoard` tăng tốc gấp ~5x (vào `PosterBoard` ở `t=47s`, `SweetBattery` ở `t=52s`). Đến `t=112s`, ngay khi `SpringBoard` bắt đầu vẽ UI đầu tiên qua `RenderBox` (`RB::DisplayList::render` -> `RB::ImageProvider::render_bitmap`), bắt được lỗi chặn UI tiếp theo: **`CRASH SpringBoard[28] sig 4 (SIGILL) sub 0x0ef8d800`** (`fcmeq v0.4h, v0.4h, #0.0`) tại `RenderBox+0x3b98`. |

---

## 2. Các thay đổi đã code, pass unit test (`17/17`) và push lên nhánh `ipados-26`

1. **`userland/src/HakiosMetalCA.m` & `hakios-metal/src/texture.cpp`**:
   - Bổ sung `-setResponsibleTaskIDs:count:` và `-setResponsibleProcess:` trên `HakiosMetalCommandBuffer` & `HakiosMetalCommandQueue`.
   - Thêm `hm_adopt_if_present` cho các runtime protocol `MTL*SPI` và fallback `hm_iogpu_peer_types` đọc type encoding từ `IOGPUMetal*`.
   - Chỉ latch cờ `_refused` trong `forwardInvocation:` khi `hm_strict()` bật.
   - Bổ sung FourCC `0x26424741` (`'&BGA'`) & `0x26424738` (`'&BG8'`), ánh xạ `MTLPixelFormat` `550`/`551` sang 4 B/px `BGRA8` (`WXYZ`).
2. **`userland/src/inject_sb.c`**:
   - Ngắn mạch `-[MCProfileConnection shouldShowSetupAssistant]`, `shouldShowCloudConfigurationUI`, `checkIn`, `checkInIfNeeded` và `-[_LSApplicationState isRestricted]`.
   - Tự động seed `MCMeta.plist` (`LastMigratedBuild = 23B85`).
   - Mở trực tiếp `/dev/console` cho `say_fd` trong `SpringBoard`, tự gọi `layers()` lúc `15s` trên main queue và có thread `startup_stall_watch` in stack nếu main queue bị giữ ở `15s/30s/45s/60s`.
3. **`tools/ipados26-root-tweaks.py`**:
   - Thêm `'com.apple.cryptexd'` vào `DISABLED_DAEMON_SUBSTRINGS`.
   - Pre-seed `MCMeta.plist` (`LastMigratedBuild = 23B85`) trong `ConfigurationProfiles` & `SystemGroup` cho các bản build rootfs mới.
4. **`xnu/patches-ipados26/zz-0108-ipados26-touch-sandbox-stage.patch`**:
   - `bsd/dev/sweet_touch.c`: Sửa `touch_focaltech()` cho FocalTech FT3519T `fw=2c` (dữ liệu slot trống điền `0x00` thay vì `0xff`).
   - `bsd/kern/sweet_amfi.c`: Cấp quyền `PRIV_DARKBOOT` (`1007`) và `12000..12099` (`PRIV_SKYWALK_*`).
   - `bsd/dev/sweet_ufs.c` & `bsd/kern/bsd_init.c`: Thêm `sweet_stage_inbox()` kích hoạt qua `boot-arg sweet_stage=1`, cho phép ghi các entry `@/abs/path` từ phân vùng `sweet_inbox` (`SPHIPAQ1`, 4K block `6781696` trên `iosroot` 26 GiB) thẳng vào HFS+ VFS trước khi `launchd` khởi chạy.
   - `iokit/Kernel/arm/SweetKeyStore.cpp`: Thêm `kAKSGetConfiguration = 31` trả về empty DER SET `{ 0x31, 0x00 }` để `profiled` không còn lỗi `0xe00002c7`.
   - `osfmk/arm64/sleh.c`: Bổ sung đầy đủ **68 biến thể lệnh ARMv8.2 `FEAT_FP16` còn thiếu** (đã biên dịch kiểm thử với `aarch64-linux-gnu-gcc -mgeneral-regs-only -Werror` và quét toàn bộ 9,993 mẫu lệnh của `RenderBox.__text`), bao gồm:
     - Vector & ASIMD Scalar compare against `#0.0`: `FCMEQ`, `FCMGT`, `FCMGE`, `FCMLT`, `FCMLE` (`0x0ef8d800`, `0x0ef8e902`, ...).
     - ASIMD Scalar pairwise: `FADDP`, `FMAXP`, `FMINP`, `FMAXNMP`, `FMINNMP` `Hd, Vn.2H` (`0x5e30d800`, ...).
     - ASIMD Scalar by-element: `FMLA`, `FMLS`, `FMUL`, `FMULX` `Hd, Hn, Vm.H[idx]` (`0x5f111082`, `0x5f309001`, ...).
     - ASIMD Scalar 3-same & 2-reg misc, `FRECPE`, `FRSQRTE`, `FRECPS`, `FRSQRTS`, `FRECPX`, toàn bộ các rounding mode `FCVTNS/NU/MS/MU/AS/AU/PS/PU`, `FRINTX`, `FRINTI`, và fixed-point `#fbits` (GP & ASIMD).

---

## 3. Trạng thái hiện tại trên phân vùng `iosroot` của điện thoại

- **Slot Android đang hoạt động**: **slot `_b`** (HyperOS, có sẵn root `su` qua KernelSU). **TUYỆT ĐỐI KHÔNG** chạy `fastboot flash boot`; chỉ dùng `fastboot boot <img_path>`.
- **Hình học `/dev/block/by-name/iosroot` (`/dev/block/sda18`)**:
  - Tổng dung lượng: `27,917,287,424` bytes (`6,815,744` block 4K = 26.00 GiB).
  - HFSX `iPadOSRoot`: `24.00 GiB` đầu (`6,291,456` block 4K).
  - `sweet_inbox` (`SPHIPAQ1`): bắt đầu tại byte `27,777,826,816` (block 4K `6781696`, rộng 128 MiB).
  - `SWEETLOG`: `1025` block 4K cuối cùng (`4,198,400` bytes).
- **Các file đã được ghi bền vững vào HFS+ `iosroot` (qua `sweet_stage=1` ở các lần boot trước)**:
  1. `/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal` (bản có `setResponsibleTaskIDs:count:` + `&BGA` + `MTLPixelFormat 550`).
  2. `/System/Library/xpc/launchd.plist` (đã đặt `Disabled=True` cho `com.apple.security.cryptexd`, tháo `_PanicOnCrash`, bật `OS_ACTIVITY_DT_MODE=YES` + `/dev/console` cho `com.apple.SpringBoard`, `com.apple.PosterBoard`, `com.apple.migrationd`).
  3. `/private/var/db/com.apple.xpc.launchd/disabled.plist`.
  4. `/redwood/lib/inject_sb.dylib` (bản có hook `MCProfileConnection` + `_LSApplicationState` + `layers()` + `startup_stall_watch`).
  5. `/private/var/mobile/Library/ConfigurationProfiles/MCMeta.plist` (`LastMigratedBuild = 23B85`).

---

## 4. Các lỗi đang mắc phải & Các điểm nghi ngờ cần kiểm tra tiếp

### 4.1. Lỗi chặn UI vừa bắt được (Đã push code fix trong `zz-0108`, CHƯA RAM-boot kernel mới để verify)
- **Triệu chứng ở lần boot #6 (`t=112s`)**:
  ```text
  CRASH SpringBoard[28] sig 4 code 0x200000001 sub 0xef8d800 slide 0x1cb38000 mh 0x1022cc000
  CRASH SpringBoard pc 0x1b2823b98 lr 0x1b2916de0 sp 0x16e3edb40 fp 0x16e3ee010 far 0x0
  CRASH SpringBoard bt 0x1b28ceb78 0x1b2876610 0x1b2947fbc 0x1b2895328 0x1b2876610 0x1b28740e4 0x1b28e8070 0x1b28e8598
  ```
- **Giải mã**: `0x1b2823b98 - 0x1cb38000 = 0x195cebb98` (`RenderBox+0x3b98`, được gọi từ `RB::ImageProvider::render_bitmap` -> `RB::DisplayList::render`), mã lệnh `0x0ef8d800` là `fcmeq v0.4h, v0.4h, #0.0`. Ngoài ra trong `RenderBox.__text` còn dùng `fcmlt v2.4h, v8.4h, #0.0`, `faddp h0, v0.2h` (`0x5e30d800`) và `fmla h2, h4, v1.h[1]` (`0x5f111082`).
- **Việc cần làm ngay**: Chờ workflow GitHub Actions `xnu-ipados26` của commit mới nhất hoàn tất, tải `kernel.development.sweet` mới về, đóng gói boot image (`--gpu --autoreboot 150`, **không** cần `sweet_stage=1` vì các dylib/plist đã nằm sẵn trên `iosroot`) và RAM-boot để xác nhận `SpringBoard` vượt qua `RenderBox` và vẽ màn hình khóa / màn hình chính!

### 4.2. Điểm nghi ngờ #1: Thời gian khởi động `SpringBoard` (~50–90s) trong `___MCHasMigrated_block_invoke`
- **Hiện tượng**: Ở lần boot #6 (vẫn dùng kernel cũ chưa có `SweetKeyStore sel 31`), mẫu `SMP SpringBoard t0` lúc `t=90s` cho thấy `SpringBoard` vẫn đi qua `-[MCProfileConnection effectiveBoolValueForSetting:]` -> `___MCHasMigrated_block_invoke` vì thư mục `/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library` thuộc quyền `root` (`0:0`), nên `SpringBoard` (`uid=501 mobile`) chỉ ghi được `/private/var/mobile/Library/ConfigurationProfiles/MCMeta.plist` chứ chưa tạo được `Library/ConfigurationProfiles/MCMeta.plist` trong `SystemGroup`.
- **Hướng xử lý**:
  1. Kiểm tra trên kernel mới (đã có `SweetKeyStore` `kAKSGetConfiguration = 31`): xem `profiled` đã hết báo `SWEET AKS: profiled sel 31 ... -> 0xe00002c7` và tự tạo xong `ConfigurationProfiles/MCMeta.plist` trong `SystemGroup` chưa.
  2. Nếu vẫn còn chậm lúc khởi động: thêm tạo thư mục cha (`vn_create` / `vnode`) vào `sweet_stage_inbox` trong `bsd/dev/sweet_ufs.c` (chạy dưới `vfs_context_kernel()` = `root`) để stage trực tiếp `MCMeta.plist` vào `SystemGroup`, hoặc hook `___MCHasMigrated_block_invoke` / `-[MCProfileConnection effectiveBoolValueForSetting:]` trong `inject_sb.c`.

### 4.3. Điểm nghi ngờ #2: Có thể còn lệnh ARMv8.2+ ngoài `RenderBox` trong các framework khác
- `RenderBox.__text` đã được quét sạch 100% chống lại `aarch64-linux-gnu-as -march=armv8-a` (ngoài LSE atomics đã có `sweet_emulate_lse`, chỉ có các lệnh `FEAT_FP16` nay đã được bổ sung trọn bộ 68 biến thể trong `zz-0108`).
- Tuy nhiên nếu một framework khác (như `CoreGraphics`, `vImage`, `AppleJPEG`, `ImageIO`) thực thi một lệnh ARMv8.1/v8.2 hiếm (ví dụ `SQRDMLAH` dạng chưa khớp hoặc lệnh `FEAT_BF16`/`FEAT_I8MM` nếu có), `SWEETLOG` sẽ in ngay dòng `CRASH <proc> sig 4 ... sub 0x<insn>` — chỉ cần đọc `sub` trong `SWEETLOG` là biết ngay lệnh nào.

### 4.4. Điểm nghi ngờ #3: `MessagesBlastDoorService` crash nền (`sig 5` `brk`)
- Trong log xuất hiện định kỳ:
  `CRASH MessagesBlastDoo[...] sig 5 code 0x600000001` tại `libswiftCore.dylib+0x1358c0` <- `BlastDoor+0xf2d38`.
- Đây là XPC service giải mã tin nhắn chạy nền, **không chặn UI `SpringBoard`**, nhưng làm `ReportCrash` chạy tốn một phần I/O. Có thể tắt trong `launchd.plist` hoặc kiểm tra container của nó sau khi UI đã lên ổn định.

### 4.5. Điểm nghi ngờ #4: Giới hạn độ dài `boot-args` (`607` bytes) & `redwood-gl` slots trong `PosterBoard`
- `tools/ipados26-boot.sh` khi ghép `--gpu` + `--autoreboot 300` + tham số phụ như `"sweet_stage=1"` tạo chuỗi cmdline ~615 bytes, vượt giới hạn `BOOT_LINE_LENGTH - 1` (`607` bytes) của `shim/mkboot.py`. Khi cần truyền thêm boot-arg phụ, bỏ bớt `keepsyms=1` là vừa đẹp (~603 bytes).
- Trong `PosterBoard`, `redwood-gl` báo `function_supported OFF, function_uniform OFF` (do địa chỉ slot mặc định là của iOS 16, còn `/redwood/etc/sapphire-offsets.conf` chưa được tạo trên `iosroot`). CoreAnimation và `backboardd` hiện render bằng Metal (`HakiosMetal`) nên không phụ thuộc GLES, nhưng nếu hình nền khóa của `PosterBoard` bị đen có thể truyền `wallpaper_freeze=2` hoặc chạy `tools/ipados26_dsc_offsets.py` để stage `/redwood/etc/sapphire-offsets.conf`.
