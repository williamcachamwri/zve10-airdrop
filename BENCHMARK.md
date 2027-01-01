# Gửi một ảnh 13 MB mất bao lâu?

Trên Sony ZV-E10 Gen 1 firmware 2.02, lượt nhanh nhất mất **11,088 giây để tải ảnh** và **14,035 giây từ khi client bắt đầu gửi đến khi ghi nhận phản hồi**. Mốc thứ hai gồm cả việc tạo thumbnail, kết nối và chờ chấp nhận. Cả hai đều chưa tính thời gian mở trang và quét thiết bị.

## JPEG gốc 13.043.180 byte

| Cấu hình | Máy nhận | Thời gian upload (s) | KiB/s | MB/s | TCP retrans_total |
| --- | --- | ---: | ---: | ---: | ---: |
| T-paced | iPhone iOS 26 | 18,604 | 684 | 0,701 | 392 |
| T-paced | iPhone iOS 26 | 16,605 | 767 | 0,785 | 291 |
| Y-24 | Windows với NekoDrop | 52,940 | 240 | 0,246 | 82 |
| Y-24 | iPhone iOS 26 | 11,088 | 1.148 | 1,176 | 249 |

T-paced giới hạn nhịp phát và phục hồi gói. Y-24 cho phép phát dữ liệu lớn ở 24 Mb/s khi đủ điều kiện [về kênh, tín hiệu và luồng TCP](RADIO.md). Tên cấu hình là nhãn thí nghiệm nội bộ. Bản công khai còn có sửa đổi cách hiển thị người nhận (Z-names) chưa có số đo upload riêng.

Lượt Y trên iPhone nhanh hơn lượt T tốt nhất khoảng **49,8%** tính theo thông lượng. Mới có một lượt Y hoàn tất trên iPhone trong tập đo này. Điều kiện vô tuyến và hoạt động của các thiết bị xung quanh chưa được kiểm soát. Chưa thể suy ra tốc độ ổn định hoặc quy toàn bộ mức tăng cho một thay đổi.

Bảng chỉ tính lượt kết thúc bằng HTTP 200 của `/Upload`. Có cả lượt kết nối Windows hết hạn trước TLS, trong đó có hai lần thử sau lượt iPhone nhanh nhất. Một số log bị ngắt giữa lần thử lại. Không suy ra tỉ lệ thành công từ bốn dòng này. Mức 5–24 KB/s ở các bản đầu do người thử ghi nhận trong điều kiện khác.

## Đọc log

Trích các mốc trên đồng hồ đơn điệu của máy ảnh, đã bỏ định danh và tên ảnh.

```text
7325.708  START             13043180 B
7326.083  ASK built         exif=5276 jp2=7193
7326.104  TCP connected
7326.511  TLS OK            cipher=0xcca8
7328.619  ASK reply         http=200
7339.743  TCP receipt       unacked=0 outq_bytes=0 retrans_total=249
7339.746  UPLOAD OK         13043180 B in 11088 ms = 1148 KB/s
```

- Dùng kích thước JPEG chia cho thời gian đo từ đầu vòng truyền dữ liệu đến phản hồi HTTP thành công. Dòng `AD_STATE:OK` dùng KiB/s, lấy phần nguyên. Để đổi ra MB/s, lấy số byte chia cho số giây rồi chia 1.000.000.
- `AD_PROGRESS` có thể đi trước dữ liệu đã nhận vì hàng đợi TCP vẫn còn byte chưa gửi. `retrans_total` là bộ đếm TCP tích lũy của kết nối, không phải số lần radio thử lại.
- HTTP 200 cho biết bên nhận đã trả lời thành công. Việc mở được ảnh, thumbnail trong popup và kiểm tra hash ở đích cần xác nhận riêng.

## Quét và đo thử đường truyền

| Phiên | Thấy mDNS sau (s) | Có tên sau (s) |
| --- | ---: | ---: |
| T | 0,310 | 1,060 |
| W | 0,144 | 0,808 |
| Y | 1,184 | 3,380 |

Mốc 0 là lúc scanner chạy, chưa tính lúc nạp module Wi-Fi. Ở phiên Y, thiết bị Windows hết hạn TLS trước khi lấy được tên iPhone. Một hàng cho mỗi phiên chỉ minh họa độ biến thiên.

Với client đo riêng cho phép thêm 1 MiB vào mỗi POST `/Discover`, nhóm đối chứng hoàn tất 5/5 lượt ở 784,7 KiB/s, nhóm thử tốc độ cao hoàn tất 7/7 ở 1.013,6 KiB/s. Tính bằng tổng byte chia tổng thời gian POST, chưa tính bắt tay. Dữ liệu đệm chỉ đo đường truyền. Client phát hành giữ giới hạn thông thường.

## Đo lại

1. Dùng một JPEG thử không nhạy cảm, một máy nhận, cùng vị trí và cùng phiên bản phần mềm. Ghi kênh, RSSI, lịch AWDL và các thiết bị cùng hoạt động.
2. So sánh OWL với `OWL_BULK_24=0` và mặc định, xen kẽ A/B và B/A. Giữ các biến khác cố định. Kiểm tra bộ đếm `bulk_24` để biết chế độ nhanh có thực sự chạy.
3. Tách thời gian chờ popup ra khỏi thời gian truyền. Ghi cả lỗi TCP, TLS, HTTP, thời gian hết hạn và lượt hủy. Đối chiếu `send_ui.log` và `owl_ui.log` trước khi tắt máy.
4. Với đủ mẫu, báo trung vị, khoảng dao động, số lần thành công trên tổng số lần thử và hash ảnh ở hai đầu nếu có thể. Không công khai nhật ký thô có định danh thiết bị.
