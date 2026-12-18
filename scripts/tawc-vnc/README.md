# TAWC VNC on a Debian rootfs (Xvfb + TigerVNC + noVNC)

远程观看 Debian rootfs 桌面的方案：全部在 distro 里，不在手机屏上画：

    Xvfb :4 (1440x900x24, virtual framebuffer X server)
      ├─ icewm               窗口管理
      ├─ pcmanfm --desktop   桌面图标层
      ├─ x0vncserver 5904    TigerVNC (RFB, VncAuth, 密码 /root/.vnc/passwd)
      └─ websockify 0.0.0.0:6082  →  浏览器 http://<ip>:6082/vnc.html
                                    或原生 VNC 客户端 <ip>:5904

rootfs 里的脚本是 `/usr/local/bin/start-vnc.sh`（幂等拉全栈）及
`vnc-run` / `vnc-clash.sh` / `vnc-status.sh` / `vnc-qterminal` /
`vnc-ip-watch.sh`、`start-vnc-desktop`、`stop-vnc.sh`。它们不是本仓库
的文件，只把关键点记在这里。

## accept → accept4（tawcroot 新 ABI 的坑）

Android 的 untrusted_app filter 只允许 `accept4`（syscall 242），对旧
`accept`（202）返回 ENOSYS（errno 38，「Function not implemented」）。
glibc 系旧 X11 服务端（Xvfb / Xephyr / TigerVNC）在 `accept()` 上死循环：

    _XSERVTransSocketUNIXAccept: accept() failed
    ... Unable to accept new connection: Function not implemented (38)

`tawcroot/src/syscalls_socket.c` 本来有一个 `handle_accept`：
把旧 accept 交给 `tawcroot_handoff(uc, TAWC_SYS_accept4, ...)` 以
`accept4(fd, addr, addrlen, 0)` 代跑；但它和它的 dispatch install 被
`#if defined(__x86_64__)` 包着，所以 aarch64（arm64 手机）没有 handler。
现在改成 `#if defined(__x86_64__) || defined(__aarch64__)`。

**对已经装好的旧 APK**（未含上面这个修）用预加载 shim 兜底：
`shim-accept.c`（同目录）→ `gcc -shared -o shim-accept.so shim-accept.c`，
放 `/usr/local/lib/shim-accept.so`（755），并在 `start-vnc.sh` 的
`unset … LD_PRELOAD` 之后加：

    export LD_PRELOAD=/usr/local/lib/shim-accept.so

这样 Xvfb 和 x0vncserver/X0tigervnc 都能继承到。
（`/usr/include/aarch64-linux-gnu/sys/socket.h` 里有两者的原型：
`accept(fd, addr, addrlen)` 与 `accept4(fd, addr, addrlen, flags)`。）
