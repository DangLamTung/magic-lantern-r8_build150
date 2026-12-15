# R8 Open Gate 4K50 10-bit HEVC + C-Log3 — trạng thái & việc còn lại

Cập nhật 2026-12-14 23:30 (Asia/Saigon). Commit liên quan: `5414605` (Suite A 0x80), `6b836dc` (Heap 1),
`239ac12` (ring5/heap5 test), `ed59c3d` (CME=7), `bd7cd0fb`… xem `git log --oneline -20`.

## 1. Kết quả: ĐÃ QUAY ĐƯỢC
Ba clip liên tiếp trên thẻ, **HEVC Rext 10-bit 4:2:2 (C-Log3), 3840×2560, 50 fps, 323 Mbit/s**:

| File | Thời lượng | Frame | Dung lượng |
|---|---|---|---|
| `MVI_7700.MP4` | 102,72 s | 5136 | 4,15 GB |
| `MVI_7701.MP4` | 102,72 s | 5136 | 4,15 GB |
| `MVI_7702.MP4` | 28,52 s | 1426 | 1,16 GB |

- Cả 3 clip: `codec_name=hevc`, `profile=Rext`, `pix_fmt=yuv422p10le`, `r_frame_rate=50/1`.
- Lifecycle (OGATE.LOG): `RS0 r=1`, `RS1 r=1`, `RS2 r=1`, `ST1` (`refB=0`), rồi `RS0 r=2`, `RS1 r=2`,
  `ST1 r=2` (`refB=0`); heap 11 `FREED` mỗi lần stop.
- **Đây là lần đầu 4K50 Open Gate 10-bit ghi được**, và clip dài hơn mọi clip 8-bit trước đó (13,68 s max).

## 2. Cấu hình đã chạy được (preset `Enable OG 50/60p 10-bit (exp)`)
Trong `ml_build_r8_150/modules/ogate/ogate.c` (`og_hfr_10bit == 1`):

1. **Suite A = 0x80** (heap 5 = 166,08 MiB): redirect `0xE0770BCC` `bl 0xE076F78A` → `bl 0xE076F8C4`
   (`0xFDDDF7FE → 0xFE7AF7FE`). Constructor kind-1 dùng request 0x80 / template `0xE0F3FB28`.
   Log xác nhận: `sA=0xe0f3fb28`, `b5sz=0xa615400`, `h5s=0xa615400` (166,08 MiB), `h5u=0x7d5b000` (125,35 MiB).
2. **Ring = 7** (S8/S9/S10: `0xE0902D1C`, `0xE0902D60`, `0xE0902D64`), **CME = 10 stock** (C1/C2 không patch).
3. **M1 = 0x06980000** (105,50 MiB = 7 × 15,00 MiB), **M4 = 0x00019000** (100 KiB).
4. **M2 = 0x00D00000 (13,00), M3 = 0x006C0000 (6,75)**, **ở lại Heap 5** (không dùng heap 11/heap 1).
5. **Pool 11 −8 MiB** (nhóm non-HFR: `0xE05AC4A0/C0` = `0x1ADBC8C0`/`0x07E77D40`).
6. Các patch chung OG: slot0 row6→0, PostDev 2560, OutImageSize 6192×4120, aegrid 4000, timing T2/T6,
   hivtbl, encsize2, level 61 + HEVC UHD rows.

Tổng heap 5: `105,00 + 13,00 + 6,75 + 0,10 = 124,85 MiB ≤ 166,08`.
Heap 11 (Suite B): `h11u=0x1DFC88C0` (479,65 MiB) không đổi, `h11s=0x1E261000` (482,38 MiB).

## 3. Vì sao trước đó fail (tóm tắt chuỗi điều tra)
| Thử | Kết quả |
|---|---|
| Ring=7/CME=10, M1 105,5, M2..M4 → Heap 11 (8-bit preset, dùng cho 10-bit) | **abort <40 ms**, ISR ring dừng ở `ImgTbl[6]` trước 3 lệnh alloc M2/M3/M4 |
| +16 MiB Pool11, M1 106,25, CME=7, Heap 1 | vẫn abort (Heap 1 chỉ 4,01 MiB — Suite A chỉ có 2 block) |
| **Ring=5/CME=10, M1 85, M2..M4 Heap 5** (đúng layout 25p) | **qua setup, encode 3 frame @50fps** rồi dừng (ring 5 < 7 in-flight) |
| **Ring=7 + M2..M4 Heap 5 + Suite A 0x80 (166 MiB)** | **CHẠY** (mục 1) |

Kết luận nguyên nhân gốc: **10-bit 50p cần M2..M4 nằm trong Heap 5** (cùng suite CodecMgr tự mở);
khi chúng ở Heap 11 (Suite B, mở theo đường khác) thì cấp phát thất bại im lặng → abort ở setup.
Ring 7 cần Heap 5 ≥ 124,85 MiB → phải dùng Suite A 0x80 (166,08 MiB).

## 4. VẤN ĐỀ CÒN LẠI: "vạch" (line artifact)
User báo: quay OK nhưng **bị vấn đề vạch**. Chưa xác định được trong dữ liệu hiện có:
- Đã trích frame: `MVI_7702` t=2/10/16,5/20 s; `MVI_7701` t=30/60/90 s.
- Phân tích số học full-res: không có cột/dòng bất thường cố định; không sọc lặp (FFT cột); không dải
  đen/trắng ở biên; các hàng đầu/cuối bình thường; không hàng nào bị clip 0/255.
- Ảnh mẫu toàn tối/che ống kính nên có thể vạch không hiện rõ.

Cần user cung cấp: vạch **ngang hay dọc**, vị trí (giữa/trên/dưới/cạnh), màu, xuất hiện trong **file quay**
hay chỉ **LV/playback**, và **file + giây** (hoặc ảnh màn hình).

Hướng nghi vấn khi có frame:
- Vạch ngang cố định 1–2 dòng: lệch PostDev/readout ở 2560 (dòng lặp/dính) → sửa `postdev`/`CVrmCalc`
  (`0xE05E77F8` HeightCMEReduct) hoặc timing row6.
- Vạch dọc: lệch crop ngang (6192→3840) / EDMAC.
- Vạch chỉ ở LV: khác file, kiểm HUD/LV window (`ogate_lv_win_apply`).

## 5. Việc còn mở / nợ kỹ thuật
1. ✅ (đã sửa) **`BLK`/`BLKB` dump `none`**: `ogate_blk_line` giờ đọc được template ROM (`0xE0F3F7C8`/`0xE0F3FB28`,
   `0xE0000000..0xE4000000`) và in số block thật (`obj+4`), kèm `p/base/size` từng block.
2. ✅ (đã sửa) **Verify `encpool` báo "stock"** cho preset 10-bit: `r_ok` có nhánh riêng cho `og_hfr_10bit`
   (R2=7, C2=10, M1=0x06980000, sl=0x1ADBC8C0, heap-id stock 0x9814348C → `PATCHED`).
3. ✅ (đã sửa) **Nhãn log**: `encpool apply OK` in đúng `ring=7/cme=10+SuiteA80` cho preset 10-bit;
   `encpool:` đổi `h11=` → **`hid=`** (đó là ô heap-id `0xE0902F38`, không phải heap 11).
4. ✅ (đã sửa) Bỏ nhãn "(exp)": menu giờ là **`Enable OG 50/60p 10-bit`**; help preset 50/60p 8-bit đã bỏ câu
   "REC at 50p is still experimental".
5. **8-bit preset** vẫn dùng Suite A 106,58 + Heap 11; nếu muốn thống nhất có thể chuyển 8-bit sang Suite A 0x80
   (còn nhiều chỗ hơn) — không bắt buộc, hiện 8-bit đã chạy tốt.
6. **Sau khi chạy preset 10-bit rồi Revert**: `ctx`/Suite A đang ở layout 0x80; đổi sang preset 8-bit trong cùng
   phiên sẽ dùng layout 0x80 (heap 5 166 MiB) — vô hại nhưng verify/pool11 có thể lệch; nên reboot khi đổi preset.
7. **Rủi ro refcount**: redirect chỉ ăn khi Suite A mở mới (`refA==0`). Nếu đã quay clip trước khi áp preset 10-bit
   (Suite A đã mở bằng 0x6B) thì redirect không ăn → chết im lặng như cũ. Quy tắc: **cold boot rồi áp preset 10-bit ngay**.
8. **Dải bus 0x80 chồng suite khác**: nếu suite đó đang giữ → request chờ 120 s rồi assert `0x76F`
   (`0xE076F8F0`). Chưa gặp.
9. **Chưa test**: đổi mode sau khi quay (24/25p → lại 50p), REC→stop→REC trên preset 10-bit nhiều lần
   (mới có 2 clip liên tiếp trong cùng phiên), playback trên máy, và 60 s+ với IPB Light.
10. **"Vạch"** (line artifact) do user báo — chưa tái hiện trong frame mẫu; cần file + giây cụ thể (xem §4).

## 6. Tài liệu liên quan
- `analysis/CLAUDE_REVIEW_SA80.md` — review redirect Suite A 0x80 (mã hoá BL, layout, rủi ro refcount).
- `analysis/CLAUDE_REVIEW_HEAP1.md` — vì sao Heap 1 vô nghĩa, Suite A chỉ có 2 block.
- `analysis/CLAUDE_REVIEW_CME7.md`, `CLAUDE_REVIEW_BW50.md`, `CLAUDE_REVIEW_10BIT50.md`, `LEAD_REVIEW_10BIT50.md`.
- `analysis/OGATE_HEAP_INSTRUMENT.md` — bộ đo HEAP/RS/ST/CVFULL.
- `analysis/R8_OGATE_4K50P_DEBUG.md` — lịch sử điều tra 4K50 (8-bit/HEVC).
