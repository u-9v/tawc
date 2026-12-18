# Debian Sid: apt source that stalls, and a stale FAILED state

## `http://deb.debian.org/debian` 会卡住 `apt-get update`

新装 Debian Sid 时 PKG_KEYRING 阶段跑 `apt-get update`；旧的默认源
`http://deb.debian.org/debian` 下到 ~10 MB 就没有后文（`Packages` 只
写完一个 partial 文件），apt-get 不会自己超时，安装器就一直卡在
「Initializing package manager…」。用户手动杀掉/超时后安装记录被写成：

    state: FAILED, failure: "apt-get update failed (exit=143)"

`DebianSid.kt` 的 `REPO_URL` 已改为可用的镜像：

    http://mirrors.ustc.edu.cn/debian

（https 的那份会因 apt-get 的证书校验失败；用 http 才通过。）
`apt-get update` 11.1 MB 约 3 秒完成。

## 清一个遗留的 FAILED 状态（不重装）

状态只存在 app 数据目录的 `<appData>/distros/<id>/metadata.json` 里
（`state` 和 `failure` 两个字段）。MCP 的 `tawc_fs_read` /
`tawc_fs_write` 接受 `scope: "app"` 参数（raw JSON-RPC `tools/call` 可
传），改 `"state": "READY"` 并删掉 `failure` 行，再列安装就显示 READY；
rootfs 内容不受影响。备份原文件先。
