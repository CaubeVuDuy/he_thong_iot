# Hệ thống IoT Giám sát Sức khỏe và Phát hiện Té ngã cho Người cao tuổi ở Viện Dưỡng Lão

**Môn học:** Kiến trúc và Giao thức IoT — Khoa Điện – Điện tử, Trường Đại học Tôn Đức Thắng (2026)  
**Nhóm thực hiện:** Hứa Vũ Duy (42300141) · Dương Thành Long (42300176)  
**Giảng viên hướng dẫn:** TS. Trần Thành Nam

---

## 1. Tổng quan hệ thống

Hệ thống vận hành khép kín trong mạng **Wi-Fi LAN nội bộ**, kết hợp 3 node vi điều khiển ESP32 theo kiến trúc **2 luồng dữ liệu độc lập** (Đai lưng → ESP-NOW → Trạm đầu giường → MQTT và Camera → HTTP), cùng thị giác máy tính **YOLO11n trên GPU** theo cơ chế bảo vệ quyền riêng tư và Web Dashboard phân quyền 3 vai trò bảo mật 2 lớp (2FA OTP qua Gmail):

- **Mạch đai lưng không dây — Node phụ (`ESP32 + MPU6050 + Pin Li-Po 3.7V`):** Lấy mẫu quán tính 6 trục ở 50 Hz qua Software I2C (có khôi phục bus 9 xung chống treo), kết hợp động học vector 3D và mạng nơ-ron đa lớp MLP lượng tử hóa Int8 (Edge Impulse TinyML). Khi phát hiện té ngã, kích còi báo tại chỗ 3 giây độc lập với mạng và truyền gói nhị phân **136 byte** qua **ESP-NOW (2,4 GHz — lớp MAC, không cần Wi-Fi Router)** tới Trạm đầu giường; tự dò kênh `1–13` ghép nối MAC và nhận ngược ACK + lệnh `BUZZER_OFF`.
- **Mạch trạm đầu giường — Node chính / Gateway (`ESP32 + MAX30102 + OLED SSD1315 + Còi 5V 2N2222`):** Thiết kế mạch in PCB 1 lớp riêng; đo nhịp tim (BPM) và SpO2 qua cảm biến quang học PPG (`I2C 0x57`), hiển thị trực tiếp lên màn hình OLED (`I2C 0x3C`), phát tiếng bíp xác nhận, đồng thời đóng vai trò **Gateway chuyển tiếp hai chiều `ESP-NOW ↔ Local MQTT (:1883)`** (4 topic JSON) giữa Đai lưng và Máy chủ trung tâm.
- **Mạch Camera hiện trường (`ESP32-CAM AI-Thinker OV3660/OV2640`):** Chạy luồng độc lập qua **Wi-Fi LAN / HTTP**, tự đăng ký IP mỗi 10 giây (`GET /api/camera/register`). Mặc định ở chế độ chờ riêng tư; khi có cảnh báo té ngã, Máy chủ chủ động kéo luồng `/stream` (MJPEG) và `/capture` (JPEG) qua Single-Socket Proxy, đẩy khung hình sang **AI Worker Python FastAPI + YOLO11n (GPU)** tại `127.0.0.1:8001` để khoanh khung đỏ định vị người ngã (`te nga`) và lưu ảnh bằng chứng.
- **Máy chủ trung tâm & Web Dashboard (`Node.js Express :3000` + `Aedes MQTT :1883` + `SQLite`):**
  - **Bác sĩ (`DOCTOR` — TK `1001`):** Xem sinh tồn/té ngã thời gian thực, mở Camera Live & khung AI YOLO trên Canvas, xem ảnh sự cố và tắt còi từ xa (`BUZZER_OFF`).
  - **Người thân (`FAMILY` — TK `3003`):** Xem lịch sử BPM, SpO2 và sự cố té ngã trong 7 ngày gần nhất (ẩn hoàn toàn Camera/còi, chặn mã `403`).
  - **Kỹ thuật viên (`TECH` — TK `2002`):** Giám sát Online/Offline 3 node (Watchdog quét 5 giây), nhật ký lỗi phần cứng, cảnh báo xâm nhập (`MQTT_INTRUSION`, `AUTH_BRUTE_FORCE`, `API_FORBIDDEN_ACCESS`) và lịch sử đăng nhập kèm IP 30 ngày.

---

## 2. Cấu trúc thư mục

```text
├── firmware_dai_lung_iot/      # Firmware ESP32 Đai lưng (Node phụ: MPU6050 + TinyML + ESP-NOW)
├── firmware_node_wired/        # Firmware ESP32 Trạm đầu giường (Node chính: MAX30102 + OLED + Gateway ESP-NOW/MQTT)
├── firmware_camera/            # Firmware ESP32-CAM AI-Thinker (OV3660 / OV2640, HTTP MJPEG/Capture)
├── backend/                    # Máy chủ Node.js Express (:3000), Aedes MQTT Broker (:1883), SQLite
├── frontend/                   # Giao diện Web Dashboard 3 vai trò (HTML5/CSS3/JS + Canvas AI)
├── ai_worker/                  # Dịch vụ Python FastAPI (:8001) chạy YOLO11n GPU (models/best.pt)
├── hardware/                   # Sơ đồ khối, sơ đồ nguyên lý & PCB Proteus (SCHE_GIUONG.pdsprj)
├── dataset/                    # 600 mẫu dữ liệu chuyển động 50 Hz huấn luyện TinyML
├── CHAY_HE_THONG.bat           # Script khởi chạy đồng bộ AI Worker và Backend
└── DONG_HE_THONG.bat           # Script dừng toàn bộ tiến trình hệ thống
```

---

## 3. Thiết kế phần cứng (Mạch trạm đầu giường)

| Sơ đồ khối | Sơ đồ nguyên lý (Proteus) | Mạch in PCB 1 lớp |
| :---: | :---: | :---: |
| ![Sơ đồ khối](hardware/so_do_khoi_mach_co_day.png) | ![Sơ đồ nguyên lý](hardware/so_do_nguyen_ly.png) | ![Thiết kế PCB](hardware/thiet_ke_pcb.png) |

---

## 4. Hướng dẫn cài đặt và chạy nhanh

### 4.1. Cấu hình Backend & Web Dashboard
1. Cài đặt thư viện Node.js:
   ```bash
   cd backend
   npm install
   ```
2. Sao chép `backend/auth_config.example.json` thành `backend/auth_config.json`, sau đó điền Gmail gửi OTP, App Password 16 ký tự và email nhận OTP của 3 tài khoản (`1001`, `2002`, `3003`).

### 4.2. Cấu hình AI Worker (Python GPU)
```bash
pip install fastapi uvicorn ultralytics opencv-python-headless numpy
```
Trọng số tinh chỉnh sẵn nằm tại `ai_worker/models/best.pt`.

### 4.3. Khởi chạy hệ thống
Chạy tệp `CHAY_HE_THONG.bat` tại thư mục gốc (mở đồng thời AI Worker tại `127.0.0.1:8001`, Local MQTT Broker tại `:1883` và Web Dashboard tại `http://localhost:3000`). Dùng `DONG_HE_THONG.bat` để tắt toàn bộ dịch vụ.

### 4.4. Nạp Firmware cho 3 node ESP32
- **Trạm đầu giường (`firmware_node_wired/`) và Camera (`firmware_camera/`):**
  1. Sao chép `wifi_config.example.h` thành `wifi_config.h`.
  2. Cập nhật `WIFI_SSID_CFG`, `WIFI_PASS_CFG` và `SERVER_IP_CFG` (IP LAN của PC chạy máy chủ).
  3. Mở tệp `.ino` bằng Arduino IDE và nạp xuống bo mạch ESP32 tương ứng.
- **Đai lưng (`firmware_dai_lung_iot/`):**
  - Không cần cấu hình SSID/mật khẩu Wi-Fi. Cài thư viện Edge Impulse `te_nga_inferencing` trong Arduino IDE, giữ cùng thư mục với `espnow_protocol.h` rồi nạp xuống ESP32. Khi vận hành, bật **Trạm đầu giường** trước để vào Wi-Fi/MQTT, sau đó bật **Đai lưng** để tự dò kênh `1–13` và ghép nối ESP-NOW.
