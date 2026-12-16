# sbpipe

`sbpipe` is a Linux loadable character-device driver that implements two independent, in-kernel byte streams backed by ring buffers. It is the ELT3297 Linux Device Driver project; the design and test results are described in [Report/LDD_Project.pdf](Report/LDD_Project.pdf) (source: [Report/LDD_Project.tex](Report/LDD_Project.tex)).

## Features

- Creates `/dev/sbpipe0` and `/dev/sbpipe1`, each with its own buffer and synchronization state.
- Uses a 4096-byte buffer per device by default; `capacity` can set a different positive size when the module is loaded.
- Supports blocking and `O_NONBLOCK` reads and writes, FIFO byte ordering, EOF when the buffer is empty and all writers have closed, and readiness reporting through `poll()`/`select()`.
- Keeps writes of up to 64 bytes together when enough buffer space is available.
- Rejects seeking, as expected for a stream device.

## Requirements

- Linux with kernel headers/build files matching the running kernel.
- GNU Make and a C compiler. The stress test also needs POSIX threads.
- Root privileges (or `sudo`) to load and unload the kernel module and set device permissions.

The Makefile defaults to `$(HOME)/linux-5.15.163` as the kernel build directory. If your headers/build tree are elsewhere, override `KDIR` as shown below. The kernel build tree should match `uname -r`.

## Build

From the repository root:

```sh
make -C driver
gcc -O2 -Wall -Wextra -Werror tests/test_basic.c -o tests/test_basic
gcc -O2 -Wall -Wextra -Werror -pthread tests/test_stress.c -o tests/test_stress
```

To use a different kernel build directory:

```sh
make -C driver KDIR=/path/to/kernel/build
```

The module output is `driver/sbpipe.ko`. Generated build products and test binaries are ignored by Git.

## Load and use

Load the module and grant the current user access to the device nodes:

```sh
sudo insmod driver/sbpipe.ko
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
```

The driver creates both device nodes when it loads. For a quick write/read example, open a writer and reader in separate terminals because ordinary blocking opens may wait for the other endpoint:

```sh
# Terminal 1: read from device 0
cat /dev/sbpipe0
```

```sh
# Terminal 2: write to device 0
printf 'hello sbpipe\n' > /dev/sbpipe0
```

The stream is byte-oriented; one read may return fewer bytes than requested. Applications that need fixed-size records should handle partial reads. Device 1 is separate and uses `/dev/sbpipe1`.

Optional module parameters:

| Parameter | Default | Description |
| --- | ---: | --- |
| `capacity` | `4096` | Buffer capacity in bytes for each device; must be positive. |
| `trace` | `0` | Set to `1` to log driver callbacks. |
| `disable_lock` | `0` | Set to `1` to disable read/write locking for deliberate race-condition experiments. Do not use for normal operation. |

For example, load with a 1024-byte buffer and callback tracing enabled:

```sh
sudo insmod driver/sbpipe.ko capacity=1024 trace=1
```

Unload after closing all open device descriptors:

```sh
sudo rmmod sbpipe
```

The kernel holds the module while device files are open, so `rmmod` fails until users close them. Unloading removes the device nodes.

## Run the tests

With the module loaded using the default capacity and locking enabled, run:

```sh
./tests/test_basic
./tests/test_stress          # 60 seconds by default
./tests/test_stress 10       # choose a shorter/longer duration in seconds
```

`test_basic` covers FIFO order and capacity, stream seeking, blocking and nonblocking I/O, EOF, signal interruption, invalid user pointers, poll readiness, and device isolation. `test_stress` runs four writers and four readers with 32-byte packets and checks packet integrity and counts.

The repository also includes `run_all_tests.sh`. Its current negative-test step uses the undefined shell variable `STRESS_BIN` (it should refer to `tests/test_stress`), so the script does not complete successfully as written. The manual commands above run the basic and normal stress suites. For a deliberate unlocked run, unload and reload with `disable_lock=1`, run the stress binary, then unload the module; race-condition results are nondeterministic:

```sh
sudo rmmod sbpipe
sudo insmod driver/sbpipe.ko disable_lock=1
./tests/test_stress 5
sudo rmmod sbpipe
```

## Project files

```text
driver/sbpipe.c       Kernel driver source
driver/Makefile       Out-of-tree kernel module build rules
tests/test_basic.c    Functional and edge-case test suite
tests/test_stress.c   Concurrent packet integrity stress test
run_all_tests.sh      Combined test runner (see note above)
Report/               Project report source, PDF, and figures
```
