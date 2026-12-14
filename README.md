# sbpipe – character device hoạt động như pipe

Bài tập lớn môn Lập trình điều khiển thiết bị (ELT3297), HK I 2026–2027.
Sinh viên: Hoàng Nghĩa Tuấn – 23020877.

`sbpipe.ko` phát triển từ driver `simplebuf.c` (Lab 5, commit đầu tiên của repo).
Module tạo hai thiết bị `/dev/sbpipe0`, `/dev/sbpipe1`; mỗi thiết bị có ring buffer
`capacity` byte (tham số module, mặc định 4096), một mutex và hai wait queue riêng.

## Cấu trúc thư mục

| Đường dẫn | Nội dung |
|---|---|
| `sbpipe.c` | mã nguồn driver |
| `Makefile` | build module (`make`), build các phiên bản lỗi (`make bugs`) |
| `bugs/*.patch` | phiên bản cố ý có lỗi: `nolock` (bỏ lock trong read/write), `nolock_read`, `nolock_write` (chỉ bỏ ở một phía, dùng để khoanh vùng lỗi), `sleep_in_lock` (ngủ khi giữ mutex), `spin_copy` (copy_*_user khi giữ spinlock) |
| `tests/sbtest.c` | test chức năng T03–T16, mỗi test là một lệnh con |
| `tests/sbstress.c` | stress test nhiều luồng / nhiều tiến trình, dữ liệu tự kiểm chứng (T17–T19) |
| `tests/run_tests.sh` | script duy nhất chạy toàn bộ T01–T21, theo dõi dmesg, mã thoát 0 khi tất cả đạt |
| `results/` | log của lần chạy cuối cùng và của các phiên bản lỗi |

## Nền tảng đã dùng

- Máy ảo Ubuntu x86-64 (QEMU 11.1 + WHPX trên Windows 11), **4 vCPU**, 2 GB RAM.
- Kernel **7.0.14** (`uname -r` = `7.0.14-sbpipe`), build từ mã nguồn kernel.org với
  `x86_64_defconfig` + `kvm_guest.config` + các tuỳ chọn debug:
  `CONFIG_PREEMPT`, `CONFIG_PROVE_LOCKING`, `CONFIG_DEBUG_ATOMIC_SLEEP`,
  `CONFIG_DEBUG_SPINLOCK`, `CONFIG_DEBUG_MUTEXES`, `CONFIG_KASAN`,
  `CONFIG_DEBUG_KMEMLEAK`, `CONFIG_DETECT_HUNG_TASK`, `CONFIG_SOFTLOCKUP_DETECTOR`.
- Trình biên dịch: gcc 15 (cùng trình biên dịch đã build kernel).

## Biên dịch module

Trên máy có cây nguồn kernel đã build (ở đây là WSL2, `~/linux-7.0.14`):

```sh
make                      # = make -C ~/linux-7.0.14 M=$PWD CC=gcc-15 W=1 modules
make KDIR=/duong/dan/kernel KCC=gcc   # neu kernel o cho khac / build bang gcc khac
make bugs                 # build/<ten_bien_the>/sbpipe.ko cho moi file bugs/*.patch
```

Với Ubuntu dùng kernel của bản phân phối: `make KDIR=/lib/modules/$(uname -r)/build KCC=gcc`.
Module biên dịch với `W=1` không có cảnh báo nào.

## Nạp / gỡ module

```sh
sudo insmod sbpipe.ko                 # capacity = 4096
sudo insmod sbpipe.ko capacity=1000   # 64 <= capacity <= 1048576
ls -l /dev/sbpipe*                    # udev tu tao 2 nut thiet bi
sudo rmmod sbpipe
```

## Chạy bộ test

Chép cả thư mục vào máy ảo (cần `sbpipe.ko` đã build ở thư mục gốc), rồi:

```sh
cd tests
make                                   # build sbtest, sbstress (-Wall -Wextra -Werror)
sudo ./run_tests.sh                    # toan bo T01..T21, stress 60 s
echo $?                                # 0 neu tat ca DAT
sudo ./run_tests.sh -m ../build/nolock/sbpipe.ko   # chay tren phien ban loi
```

Tuỳ chọn: `-t <giây>` thời gian stress T17 (mặc định 60), `-o <thư mục>` nơi lưu log
(mặc định `tests/results/`). Mỗi lần chạy sinh `test-<thời điểm>.log` (toàn bộ output)
và `dmesg-<thời điểm>.log` (dmesg từ đầu đến cuối lần chạy).

Script tự nạp lại module nhiều lần (T02 thử `capacity=1000` và `capacity=10`), cuối
cùng gỡ module (T20). Mọi dòng dmesg khớp Oops/BUG/WARNING/lockdep/KASAN/hung task trong
thời gian của một test làm test đó không đạt; T21 kiểm tra lại cho cả lần chạy và cờ taint.

Lưu ý: phiên bản `spin_copy` làm kernel bị đánh dấu taint `W`; cần khởi động lại máy ảo
trước khi chạy lại bộ test trên driver đúng.

## Danh sách test

| ID | Yêu cầu trong đặc tả | Nội dung |
|---|---|---|
| T01 | Cấu trúc 1, 2 | nạp module, major động, `/dev/sbpipe0..1`, `/sys/class/sbpipe` |
| T02 | Cấu trúc 3 | capacity mặc định 4096, `capacity=1000`, `capacity=10` bị từ chối |
| T03 | Cấu trúc 3 | hai thiết bị không dùng chung buffer, lock, wait queue |
| T04 | Cấu trúc 4 | `lseek`, `pread`, `pwrite` → `ESPIPE` |
| T05 | Hành vi 1 | read có dữ liệu: tối đa n byte, cũ trước, xoá khỏi buffer |
| T06 | Hành vi 1, 4, 6, 10 | 200 000 thao tác ngẫu nhiên so với mô hình ring buffer |
| T07 | Hành vi 2 | read ngủ khi rỗng và còn writer |
| T08 | Hành vi 3 | read trả về 0 khi rỗng và hết writer |
| T09 | Hành vi 4 | write lưu nhiều nhất có thể |
| T10 | Hành vi 5 | write ngủ khi đầy |
| T11 | Hành vi 6 | write ≤ 64 byte lưu trọn một lần |
| T12 | Hành vi 7 | `O_NONBLOCK` → `EAGAIN` |
| T13 | Hành vi 8 | tín hiệu khi đang ngủ → `-ERESTARTSYS` (EINTR / tự chạy lại với SA_RESTART) |
| T14 | Hành vi 9 | con trỏ user sai → `EFAULT`, buffer không đổi |
| T15 | Hành vi 10 | poll: POLLIN/POLLOUT theo trạng thái, được đánh thức |
| T16 | Đúng đắn 2 | nhả lock trước khi ngủ |
| T17 | Đúng đắn 1, Hành vi 6 | stress 4 luồng ghi + 4 luồng đọc, 60 s |
| T18 | Đúng đắn 1 | stress 4 tiến trình ghi + 4 tiến trình đọc |
| T19 | Hành vi 6, Đúng đắn 1 | stress ghi 16..64 byte xen kẽ, kiểm tra không trộn |
| T20 | Hành vi 11 | rmmod khi còn file mở; gỡ sạch (kể cả kmemleak) |
| T21 | Đúng đắn 2, 3 | dmesg và taint của cả lần chạy |
