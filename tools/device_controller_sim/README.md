# Giả lập ESP Device Controller cho RAS

Bản này mô phỏng **giao thức**, không điều khiển chân GPIO hay tải điện. Nó dùng cùng đường đăng ký `POST /api/controllers/register`, cùng lệnh Edge V2 có HMAC tại `POST /api/command`, ba ngõ SSR (GPIO 4/26/25), bốn phao (GPIO 13/14/16/17), và KWS-AC301 nối trực tiếp vào UART2 RX GPIO33 / TX GPIO32. Nhờ đó có thể thử luồng ghép, đọc trạng thái, bật/tắt và giá trị trả về trên **khu thử riêng**.

## Thử độc lập ngay trên máy

```powershell
cd 'C:\Users\ADMIN\OneDrive\Documents\ChatGPT\CrabSense 2\rail-local\hardware-device-controller\tools\device_controller_sim'
python -m unittest -v test_simulator.py
python .\simulator.py --host 127.0.0.1 --port 18080 --local-key aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
```

Bản thử local dùng cổng `18080` và khóa thử 64 chữ `a`. Mở `http://127.0.0.1:18080/`, nhập **mã thao tác giả lập** mà terminal vừa in. Trang này cho bấm chạm/nhả bốn phao, nhập chín chỉ số AC301 và xem ba SSR hiện bật/tắt thế nào. Trạng thái SSR chỉ thay đổi khi nhận lệnh Edge V2 có chữ ký từ Kiosk hoặc `sim_client.py`; nút phao không tự bật SSR.

Mở terminal thứ hai để kiểm tra phản hồi lệnh, khi chưa có Kiosk:

```powershell
python .\sim_client.py heartbeat
python .\sim_client.py on 1 --seq 1
python .\sim_client.py float 1
python .\sim_client.py meter meter_v
python .\sim_client.py off 1 --seq 2
```

Lệnh `on` chỉ thay đổi trạng thái trong bộ giả lập. Sau 8 giây không có heartbeat, trạng thái tự về OFF. Khi Kiosk đã kết nối, hãy gửi lệnh từ giao diện quản lý để kiểm tra đủ chuỗi Web/Desktop → BE → Kiosk → mạch giả lập → BE.

## Nối với Kiosk và BE thử

1. Tạo một Device Controller thử có mã `CrabSense-SIM1` và MAC `02:00:00:00:51:01`. Không dùng mã/MAC của mạch đang vận hành. Duyệt và gán nó vào một khu RAS thử. Kiosk phải dùng BE HTTPS dành cho thử nghiệm, có khóa Kiosk hợp lệ. Giữ controller thật tách khỏi khu thử.
2. Chọn IPv4 riêng của laptop mà Kiosk truy cập được. Cổng callback của Edge V2 là **80**. Kiosk phải cấu hình `EdgeV2Devices` với đúng `DeviceCode`, `LocalIp`, `DeviceKey` cấp từ BE và `LocalKey` 64 ký tự hex trùng với lệnh chạy bên dưới. Có thể để `LocalIp` rỗng nếu Kiosk nhận được IP nguồn từ đăng ký.
3. Mở terminal chạy:

   ```powershell
   python .\simulator.py --host 192.168.1.50 --port 80 --device-code CrabSense-SIM1 --mac 02:00:00:00:51:01 --local-key <64-ký-tự-hex> --kiosk-url http://192.168.1.10:8090
   ```

   Thay hai IP bằng IP laptop và Kiosk của mạng thử. Không nhập khóa thật vào file hoặc commit. `http://<IP-laptop>/api/info` cho biết ba ngõ, bốn phao và trạng thái tức thời. Terminal in `[PAIR] Approved` sau khi Kiosk/BE chấp nhận đăng ký.
4. Trên web quản trị gán controller vào khu thử, ghép từng thiết bị RAS với ngõ `OUT-01`, `OUT-02`, `OUT-03`. Đăng ký cảm biến phao `float_1_sim011` đến `float_4_sim011`. Cảm biến AC301 dùng mã riêng có hậu tố `_sim011`, gắn vào cổng **`UART2-01`**, địa chỉ bus **`2`**, thanh ghi là mã gốc (`meter_v`, `meter_a`, `meter_w`, `meter_kwh`...). Đơn vị phải khớp bảng dưới. Bản FE local đổi mã thử về kênh hiển thị tương ứng. Trên desktop đăng nhập vai trò quản lý khu để xem và gửi lệnh. Lệnh ON/OFF chỉ chạy khi BE thử cho phép điều khiển, cổng đã xác minh và Kiosk đang heartbeat. Quan sát trạng thái **thiết bị báo** sau lệnh, không lấy thông báo “đã nhận lệnh” làm kết quả.

| Mã AC301 | Hiển thị | Đơn vị API |
| --- | --- | --- |
| `meter_v` | Điện áp | `V` |
| `meter_a` | Dòng điện | `A` |
| `meter_w` | Công suất | `W` |
| `meter_va` | Công suất biểu kiến | `VA` |
| `meter_kwh` | Điện năng | `kWh` |
| `meter_hz` | Tần số | `Hz` |
| `meter_pf` | Hệ số công suất | `%` |
| `meter_min` | Thời gian chạy | `min` |
| `meter_c` | Nhiệt độ | `C` |

Mở **Điều khiển RAS** của khu thử để đối chiếu: bấm phao 1 trong trang giả lập, FE local phải đổi mức tại vị trí đã gán `float_1`; sửa `meter_v` thành 231.7 thì FE local phải hiện 231.7 V sau khi Kiosk gửi mẫu về BE. FE chỉ hiện số đo AC301 nếu mẫu trong `/api/iot/live` mới hơn 15 giây. Bật/tắt từng thiết bị trên FE, xem SSR tương ứng ở trang giả lập đổi trạng thái. Nếu FE chỉ báo “đã gửi lệnh” mà SSR chưa đổi, chưa tính là thành công.

Trong terminal giả lập:

```text
status
float 1 1
float 1 0
meter meter_v 223.4
meter meter_a 1.2
meter meter_w 267
```

   `float N 1` nghĩa là tiếp điểm phao đang tác động; Cạn hay Tràn phụ thuộc cách gán phao trên web. Khi ngừng heartbeat quá 8 giây, ba ngõ giả lập tự về OFF. Bản giả lập không chứng minh dây SSR, nguồn tải, chiều phao hay bảo vệ điện của mạch thật.

Nếu chỉ thử giao thức mà chưa có Kiosk, bỏ `--kiosk-url` và chạy trên `127.0.0.1` với cổng tùy chọn, ví dụ `--port 18080`. Kiosk Edge V2 **không chấp nhận loopback** làm IP mạch; muốn thử luồng ghép phải dùng IP LAN riêng như trên.

Firmware local đã đổi tên cổng từ `RS485-01` sang `UART2-01` cho đúng dây AC301 RX/TX trực tiếp. Việc đổi loại cổng làm tăng phiên bản sơ đồ chân của mạch khi nạp firmware; cảm biến đã gán cổng cũ phải được gán lại theo cổng mới. Không nạp thay đổi này vào mạch đang vận hành trong lúc chỉ thử giả lập.
