# sbpipe — Character Driver hoạt động như Pipe

Bài tập lớn cuối học phần môn **Lập trình điều khiển thiết bị** (Học kỳ I, năm học 2026–2027) — Trường Đại học Công nghệ, ĐHQGHN.

- **Sinh viên:** Trịnh Văn Giang
- **MSSV:** 23020803
- **Lớp:** K68E-CE1

## 1. Nền tảng thực thi

- **Máy chủ (Host):** Windows + WSL2 (Ubuntu 24.04 LTS), toolchain `aarch64-linux-gnu-gcc`, cây mã nguồn nhân tại `~/linux-arm64`.
- **Máy ảo đích (Guest):** QEMU ARM64 `virt` (`qemu-system-aarch64 -M virt -cpu cortex-a57`)
  - Kiến trúc: `aarch64`
  - Phiên bản nhân: `Linux 6.12.0` (`uname -r`)
  - CPU ảo: `4 CPU` (`-smp 4`, `nproc = 4`)
  - RAM: `2048 MiB`
  - Cấu hình gỡ lỗi bật sẵn: `CONFIG_KASAN=y`, `CONFIG_PROVE_LOCKING=y` (lockdep), `CONFIG_DEBUG_ATOMIC_SLEEP=y`

## 2. Cấu trúc thư mục

```text
sbpipe/
├── .gitignore            # Bỏ qua tệp biên dịch kernel và binary test
├── README.md             # Tài liệu hướng dẫn biên dịch, nạp và kiểm thử
├── driver/
│   ├── Makefile          # Kbuild biên dịch chéo sbpipe.ko và bản lỗi bug_nolock
│   └── sbpipe.c          # Mã nguồn character driver sbpipe
└── tests/
    ├── run_tests.sh      # Script điều phối duy nhất (chạy TC01–TC12 và kiểm tra dmesg)
    └── test_sbpipe.c     # Bộ kiểm thử đa luồng C (pthreads) hỗ trợ --capacity, --stress-only
```

## 3. Hướng dẫn biên dịch (trên WSL2)

### 3.1. Biên dịch driver `sbpipe.ko`

```bash
cd ~/sbpipe/driver
make
```

> Có thể ghi đè biến `KDIR`, `ARCH`, `CROSS_COMPILE` nếu cần (mặc định: `KDIR=~/linux-arm64`, `ARCH=arm64`, `CROSS_COMPILE=aarch64-linux-gnu-`).

Để biên dịch phiên bản cố ý bỏ khóa kiểm chứng lỗi đồng thời (`-DBUG_NO_LOCK`):

```bash
cd ~/sbpipe/driver
make clean && make bug_nolock
```

### 3.2. Biên dịch bộ kiểm thử C cho ARM64

```bash
cd ~/sbpipe/tests
aarch64-linux-gnu-gcc -Wall -Wextra -pthread -static test_sbpipe.c -o test_sbpipe
chmod +x run_tests.sh
```

### 3.3. Gửi sang máy ảo QEMU (cổng SSH `2223`)

```bash
scp -P 2223 ~/sbpipe/driver/sbpipe.ko student@localhost:~
scp -P 2223 ~/sbpipe/tests/test_sbpipe ~/sbpipe/tests/run_tests.sh student@localhost:~
```

*(Với bản lỗi, đổi tên tệp khi gửi sang guest: `scp -P 2223 ~/sbpipe/driver/sbpipe.ko student@localhost:~/sbpipe_nolock.ko`.)*

## 4. Nạp, kiểm tra cơ bản và chạy kiểm thử (trên QEMU guest)

### 4.1. Nạp/gỡ thủ công và kiểm tra cơ bản

```bash
sudo insmod ~/sbpipe.ko          # Mặc định capacity=4096 (hoặc truyền capacity=<n>)
ls -l /dev/sbpipe*               # Tự động tạo /dev/sbpipe0 và /dev/sbpipe1
sudo chmod 666 /dev/sbpipe*
echo "hello pipe" > /dev/sbpipe0
cat /dev/sbpipe0                 # Đọc lại: hello pipe
grep sbpipe /proc/devices
lsmod | grep sbpipe
sudo rmmod sbpipe
sudo dmesg | tail -n 10
```

### 4.2. Chạy toàn bộ bộ kiểm thử bằng một lệnh

```bash
./run_tests.sh ./sbpipe.ko 60
```

- Tham số 1: đường dẫn tới file `.ko` (mặc định `./sbpipe.ko`).
- Tham số 2: thời gian chạy stress test `TC11` tính bằng giây (mặc định `60`).
- Script chạy `TC01`–`TC11` (`capacity=4096`), `TC12` (`capacity=1024`), kiểm tra `dmesg`, và trả về mã thoát `0` khi tất cả đạt.
- Có thể chạy trực tiếp binary test với cờ tùy chọn: `./test_sbpipe --capacity <n> <giây>` hoặc `./test_sbpipe --stress-only <giây>`.

### 4.3. Kiểm chứng phát hiện lỗi với bản bỏ khóa (`BUG_NO_LOCK`)

```bash
# Chạy đầy đủ (thường dừng tại TC05: packet bytes interleaved!)
./run_tests.sh ./sbpipe_nolock.ko 60

# Chạy riêng TC11 trên bản bỏ khóa (phát hiện CORRUPT PACKET! / OUT-OF-ORDER/DUP SEQ!)
./run_tests.sh ./sbpipe_nolock.ko 10 --stress-only
```

## 5. Tóm tắt bộ test case

| Mã | Nội dung kiểm tra |
|---|---|
| `TC01` | Đọc/ghi FIFO, xóa sau khi đọc, hai thiết bị `/dev/sbpipe0` và `/dev/sbpipe1` độc lập |
| `TC02` | Thiết bị dạng stream (`stream_open()`), `lseek()` trả về `-1` với `errno == ESPIPE` |
| `TC03` | `read()` ngủ khi rỗng (còn writer); trả về `0` (EOF) khi đóng writer cuối |
| `TC04` | `write()` lưu tối đa tới `capacity` và ngủ chờ khi buffer đầy |
| `TC05` | `write()` `<= 64` byte nguyên tử, không xen kẽ giữa nhiều writer |
| `TC06` | `O_NONBLOCK`: `read()` khi rỗng và `write()` khi đầy trả `-EAGAIN` |
| `TC07` | Signal (`SIGUSR1`, tắt `SA_RESTART`) ngắt `read()`/`write()` đang ngủ (`-ERESTARTSYS` / `EINTR`) |
| `TC08` | Con trỏ user không hợp lệ trả `-EFAULT`, giữ nguyên nội dung buffer |
| `TC09` | `poll()` kiểm tra đủ 4 trạng thái: `EMPTY`, `PARTIAL`, `FULL` (không có `POLLOUT`), và `EOF` (đủ `POLLIN \| POLLHUP`) |
| `TC10` | `rmmod` bị từ chối khi còn tệp mở; đóng hết gỡ sạch `/dev`, `/sys/class`, `/proc/devices` |
| `TC11` | Stress test 4 writer + 4 reader trong 60 giây, kiểm tra `magic`, `checksum`, `seq` tăng ngặt theo từng writer trên mỗi reader, tổng gói & tổng `seq`, và `dmesg` sạch |
| `TC12` | Nạp lại module với tham số khác mặc định (`capacity=1024`) và chạy lại toàn bộ `TC01`–`TC09` & `TC11` (3 giây) với `--capacity 1024` |