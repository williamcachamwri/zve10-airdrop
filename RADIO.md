# Wi-Fi trên ZV-E10 và mục tiêu 10 MB/s

## Kênh nào đang chạy?

Ở phiên thử với iPhone, driver đọc lại `primary=149 chanspec=0xe09b center=155`, tức kênh chính 149 trên **5 GHz**, bề rộng 80 MHz. Lịch AWDL quan sát được có 15 ô trên kênh 149 và một ô trên kênh 6 (2,4 GHz). Máy có thể chuyển kênh theo lịch của thiết bị ở gần. Không thể suy ra mọi khung đều phát ở tốc độ VHT80 từ thông số kênh.

## Đường đi của một khung

Client đọc thẻ, đóng gói và mã hóa TLS. Linux gửi TCP/IPv6 qua `awdl0`. OWL tạo khung 802.11 và chuyển xuống driver Broadcom qua socket. Driver đẩy dữ liệu qua SDIO đến BCM4339A0. Phiên bản kiểm tra là Linux 3.0.27 và firmware Wi-Fi 6.37.39.113.

| Tệp gốc trên bản 2.02 | Byte | SHA-256 |
| --- | ---: | --- |
| bcm4339.bin | 564167 | `cbb464370e3a954736b05ed16377fc53450eda50252f2b8ffe0fd8464ff200b5` |
| bcmdhd.ko | 522740 | `bb3522abe11ec8cd73fa44ed058bf73485f62fe782a1246ec7b3743310c1ac30` |

Đối chiếu symbol và disassembly của module cho thấy `dhd_start_xmit` (0x542c), `dhd_sendpkt` (0xfb8), `dhd_bus_txdata` (0x1bc8c) cùng các lời gọi xếp hàng, kiểm soát luồng và lên lịch DPC. `dhd_txglom_enable` (0x21f98) cấu hình việc gom dữ liệu qua SDIO. Việc này khác với gom khung A-MPDU trên sóng Wi-Fi.

Ảnh firmware có chuỗi `ampdu_tx`, `ampdu_send_addba`, `ampdu_release`, `ampdu_tid`. Chưa có bằng chứng những tùy chọn này tác động lên khung do OWL tự tạo. [Mã phát khung](research/zr-airdrop-src/owl/src/tx.c) dùng Data thường và [phần Wi-Fi](research/zve10-airdrop/fw_patch/nexmon_4339_sony.c) dùng `hwrs_scb`. Yêu cầu ADDBA đến từ iPhone liên quan đến chiều iPhone phát. Chỉ đếm yêu cầu hoặc trả status 37 (từ chối) không tạo phiên Block Ack cho chiều máy ảnh phát.

## Các quyết định sau khi đo

- Chỉ cho phép 24 Mb/s sau khi người nhận chấp nhận, với gói TCP lớn của luồng đích, băng rộng đã xác nhận và RSSI từ −60 dBm trở lên. Giữ các gói điều khiển ở tốc độ cơ sở.
- [Logic phục hồi](research/zr-airdrop-src/owl/src/tx_recovery.h) hạ tốc độ ít nhất 131.072 µs nếu thấy bốn lần phát lại trong cửa sổ 100 ms. Khi phải gửi bù dữ liệu do thiếu ACK, có khoảng nghỉ chế độ nhanh 500 ms. Giới hạn sáu khung mỗi đợt và xử lý RX xen kẽ.
- Thử yêu cầu VHT80 MCS7 với payload chẩn đoán 256 KiB có lượt đạt 1.897,1 KiB/s. Một nhóm 10 lượt đạt 1.132,6 KiB/s. Các đợt so sánh xen kẽ có timeout và chưa cho thấy lợi thế ổn định so với 12 Mb/s. Thiếu máy thu độc lập để xác nhận PHY thực tế từng khung.
- Phép đo mã hóa riêng trên máy đạt 11,37 MiB/s cho ChaCha20-Poly1305 và 2,74 MiB/s cho AES-GCM. Khi gửi thật, CPU còn phải đọc thẻ, sao chép, xử lý TCP và chạy OWL.

## Tính giới hạn của cấu hình hiện tại

10 MB/s cần **80 Mb/s dữ liệu ảnh** trước chi phí giao thức. 24 Mb/s chỉ tương đương 3 MB/s thô. [Bộ điều tiết nhịp phát](research/zr-airdrop-src/owl_io_linux.c) còn cộng 110 µs mỗi khung theo mặc định.

Với MTU 1.450 byte, IPv6 và TCP tối thiểu lấy 60 byte. Giả sử 1.390 byte hữu ích và 1.499 byte tính nhịp mỗi khung.

| Tốc độ giả định | Nhịp trung bình theo công thức | Trần dữ liệu theo mô hình |
| --- | ---: | ---: |
| 24 Mb/s | ceil(1499 × 8 / 24) + 110 = 610 µs | 2,28 MB/s |
| 292,5 Mb/s | ceil(1499 × 8 / 292,5) + 110 = 151 µs | 9,21 MB/s |

Đây là ước tính cho luồng dài trước các khoảng chờ AWDL, ACK, tùy chọn TCP, TLS và mất gói. Mục tiêu 10 MB/s đòi hỏi ít hơn 139 µs cho mỗi 1.390 byte, hoặc nhiều dữ liệu hơn trong mỗi lần chiếm sóng. Cần đo độ đầy hàng đợi SDIO và CPU trong lúc tải, xác minh QoS, phiên Block Ack chiều phát và A-MPDU thực tế bằng thiết bị thu độc lập. Chưa có số đo chứng minh hệ thống này đạt 10 MB/s.

## Kiểm tra tính toàn vẹn trên thẻ

Trong một lần đọc lại bằng plugin v8, hai tệp dài hơn bản đã gửi. SHA-256 của đúng phần đầu theo độ dài dự kiến khớp, nhưng toàn tệp khác hash. Nên so sánh cả kích thước và hash sau khi nạp lại từ SD. Kiểm tra SHA-256 của thư mục tạm và `SYNC_OK` chỉ xác nhận bước chuẩn bị và kết quả ghi do plugin báo.

## Tài liệu đối chiếu

- [Apple Platform Security, AirDrop](https://support.apple.com/guide/security/airdrop-security-sec2261183f4/web)
- [OWL của SEEMOO](https://github.com/seemoo-lab/owl) và [Nexmon](https://github.com/seemoo-lab/nexmon). Bản BCM4339 trên Nexus 5 dùng firmware khác Sony.
- [Linux mac80211, quản lý phiên aggregation](https://docs.kernel.org/driver-api/80211/mac80211-advanced.html)
- [Driver brcmfmac SDIO của Linux](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/broadcom/brcm80211/brcmfmac/sdio.c) dùng để đối chiếu khái niệm. Các địa chỉ ở trên thuộc module Sony.
