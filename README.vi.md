# ZV-E10 AirDrop

[English](README.md)

Gửi ảnh JPEG từ **Sony ZV-E10 đời đầu** sang iPhone qua AirDrop. Máy ảnh đọc ảnh từ thẻ SD và truyền trực tiếp qua Wi-Fi ngang hàng. Máy tính được dùng để phát triển và đo thử.

Với ảnh thử 13.043.180 byte và iPhone chạy iOS 26, lượt nhanh nhất mất **11,088 giây cho phần upload**, khoảng 14 giây nếu tính từ lúc bắt đầu gửi. Tốc độ trung bình của lượt đó là **1,18 MB/s**. Hai lượt trước mất 16,605 và 18,604 giây. [Xem số đo và cách tính](BENCHMARK.md).

> Đây là mã nguồn thử nghiệm cho người phát triển. Chỉ thử trên ZV-E10 Gen 1, firmware máy ảnh 2.02, BCM4339A0 6.37.39.113. Không có bản cài đặt sẵn. Không dùng cho ZV-E10 II.

## Cách hoạt động

1. BLE giúp đánh thức thiết bị ở gần. OWL đồng bộ lịch kênh AWDL và tạo giao diện IPv6 `awdl0`.
2. mDNS tìm dịch vụ. Client gọi `/Discover` qua TLS để lấy tên. Chỉ khi có tên hoặc model, client mới gửi dòng `AD_PEER` cho giao diện máy ảnh.
3. Client đọc thumbnail EXIF, tạo ảnh xem trước JPEG 2000 và gửi `/Ask`. Người nhận có thể từ chối.
4. Sau HTTP 200, client truyền JPEG gốc qua `/Upload` bằng cpio và dvzip ở chế độ lưu nguyên dữ liệu. Tốc độ cuối cùng chỉ được ghi sau phản hồi HTTP 200 của lượt tải lên.

## Bản Sony kế thừa gì từ Nikon ZR?

Dự án dùng lại và điều chỉnh [mã giao thức](research/zr-airdrop-src/ad_proto.c) và phần chuyển OWL sang Linux từ [zr-airdrop cho Nikon ZR của kaconAh](https://github.com/kaconAh/zr-airdrop). Cả hai tìm dịch vụ qua mDNS, trao đổi dữ liệu dạng binary plist và gửi JPEG đã đóng gói bằng cpio và dvzip sau khi người nhận đồng ý.

| | Nikon ZR | Sony ZV-E10 |
| --- | --- | --- |
| Nền tảng | Linux ARM 64-bit, C2.00 | Cortex-A5 ARM 32-bit, Linux 3.0.27, 2.02 |
| Wi-Fi | BCM43455, brcmfmac | BCM4339A0, bcmdhd, bản vá riêng nạp vào RAM |
| TLS | OpenSSL | BearSSL |
| Thử nghiệm đã ghi nhận | JPEG sang MacBook trên bản pt181 của tác giả | JPEG sang iPhone chạy iOS 26 |

Hai thử nghiệm khác điều kiện nên chưa thể so sánh tốc độ hai máy. Bản Sony có phần khởi tạo radio, điều tiết nhịp phát, xử lý gói mất, hiển thị tên người nhận và tạo ảnh xem trước JPEG 2000 từ thumbnail EXIF riêng.

## Chọn đúng người nhận

Một mã gồm 12 ký tự hiện trong mDNS có thể thuộc về iPhone, Mac hoặc máy tính chạy phần mềm tương thích. Mã này có thể đổi giữa các phiên. Client mới hiển thị tên và bốn chữ số hex cuối của địa chỉ để phân biệt các tên trùng. Tên và hậu tố không xác thực danh tính.

Với plugin v8, hãy dùng **Send >** ở đúng dòng thiết bị. Nút gửi nhóm có thể đã chọn sẵn tất cả thiết bị. Mã tích hợp mới mặc định bỏ chọn người nhận mới. Thay client trên SD không thay đổi hành vi chọn nhóm của plugin cũ.

## Bố cục

| Đường dẫn | Vai trò |
| --- | --- |
| [client](research/zve10-airdrop/client) | Quét, TLS, ảnh xem trước và gửi luồng JPEG |
| [zr-airdrop-src](research/zr-airdrop-src) | Giao thức, OWL, đóng khung và lịch phát |
| [owl](research/zve10-airdrop/owl) | Lớp giao tiếp với Wi-Fi Sony và bản dựng OWL |
| [fw_patch](research/zve10-airdrop/fw_patch) | Mã nguồn thay đổi ảnh firmware Wi-Fi cho đúng phiên bản đã thử |
| [tools](research/zve10-airdrop/tools) | Công cụ chẩn đoán BLE và Wi-Fi |
| [src/zvp_airdrop.c](src/zvp_airdrop.c) | Phần tích hợp với plugin gốc, cần HAL và runtime của dự án mẹ |
| [tests](tests) | Kiểm thử trên máy phát triển |

## Build và kiểm tra

Từ thư mục gốc, dùng Python 3.12 trở lên, Zig qua gói Python, trình biên dịch C trên máy phát triển và Pillow có JPEG 2000. Đã thử trên Windows với Python 3.13, ziglang 0.17.1 và GCC từ MSYS2. Có thể đặt biến môi trường `CC` nếu trình biên dịch không tên `cc`.

```sh
python -m pip install ziglang==0.17.1 cryptography pillow
python research/zve10-airdrop/owl/build_owl.py
python research/zve10-airdrop/client/build_airdrop.py
python -m ziglang cc -target arm-linux-musleabi -static -mcpu=cortex_a5 -O2 -s -D_GNU_SOURCE research/zve10-airdrop/tools/zve10_ad_probe.c -o research/zve10-airdrop/tools/zve10_ad_probe.elf
python tests/test_airdrop_owl_protocol.py
python tests/test_airdrop_receiver.py
python tests/test_airdrop_module_wait.py
python tests/test_airdrop_preview.py
```

Lần build client đầu tiên tải BearSSL 0.6 và OpenJPEG 2.5.2, kiểm tra SHA-256 và tạo một định danh TLS cục bộ. **Giữ kín `client_cert.h` và file ELF của client** vì bản biên dịch có chứa khóa riêng. Thư mục đầu ra được bỏ qua trong Git.

Phần Wi-Fi cần bản gốc `bcm4339.bin` do bạn tự cung cấp và bộ công cụ ARM GNU Embedded trong `PATH` hoặc `ARM_NONE_EABI_BIN`. Chạy `python research/zve10-airdrop/fw_patch/build_fw.py --stock-fw PATH_TO_LOCAL_BIN` để build trên máy phát triển. Script từ chối ảnh firmware khác SHA-256 đã thử. Không có tệp Sony, driver nhị phân, ảnh cá nhân hoặc nhật ký thiết bị trong repo.

## Giới hạn và an toàn

- Chỉ có dữ liệu đo chiều gửi JPEG. Chưa có số đo cho MacBook, video, RAW, chiều nhận hoặc các đời máy khác.
- Giao thức tương thích thử nghiệm. Client chấp nhận chứng chỉ tự ký mà không xác thực chuỗi tin cậy. Chỉ thử với thiết bị tin cậy ở gần và ảnh không nhạy cảm. Tên file và thumbnail đi trong yêu cầu trước khi người nhận chấp nhận.
- Chưa xác nhận thumbnail hiển thị trên mọi phiên bản iOS. Quét có thể chậm hơn nếu một thiết bị không trả lời `/Discover`.
- Chưa đạt 10 MB/s. [Phân tích Wi-Fi và giới hạn hiện tại](RADIO.md).
- Repo này tách phần AirDrop từ [ZVE10-Plugin](https://github.com/williamcachamwri/ZVE10-Plugin). Phần giao diện đầy đủ, trình nạp plugin và phụ thuộc USB nằm ngoài phạm vi. `install_airdrop_to_sd.py` cần camtool, PMCA và plugin hỗ trợ đồng bộ đã chạy. Không chạy song song các lệnh USB. Kiểm tra từng máy trước khi đồng bộ.
- Các chương trình ARM là ELF tĩnh musl, soft-float, đã strip và dưới 1 MiB mỗi tệp. Plugin dùng bản firmware Wi-Fi trong lúc khởi tạo radio. Không ghi đè firmware hệ thống hoặc thư viện khởi động. Không build thư viện preload bằng Zig.

## Ghi công

[Mã zr-airdrop gốc](https://github.com/kaconAh/zr-airdrop/blob/main/NOTICE.md) theo GPL-2.0-or-later. Bản OWL dựa trên [jedbillyb/owl](https://github.com/jedbillyb/owl/tree/b18e466e7d15af818e93e4e0de8cb92f9264293d) có các thông báo riêng, gồm [giấy phép ISC của libsodium](research/zr-airdrop-src/owl/libsodium-ISC.txt) cho SipHash.

Dự án dùng [OWL](https://github.com/seemoo-lab/owl), tham khảo [Nexmon](https://github.com/seemoo-lab/nexmon) và cách đo của NekoDrop. Giữ nguyên thông báo tác quyền và [GPLv3](LICENSE) của mã nguồn gốc. TJpgDec của ChaN được lấy từ [LVGL](https://github.com/lvgl/lvgl/tree/7f07a129e8d77f4984fff8e623fd5be18ff42e74/src/libs/tjpgd). BearSSL và OpenJPEG dùng giấy phép riêng trong các gói nguồn tương ứng.

Đây là dự án độc lập, không liên kết với Sony hoặc Apple.
