# TinySocks

Small socks proxy that I created for CTFs back in April, has worked well for me so far. Figured I might as well upload it.

### Requirements:
- gcc
- mingw for cross compiling
- Linux machine for listener
- Optionally UPX for packing

### Usage:

Make:
```sh
make small
```

#### Start the server:
```sh
./server {Control Port} {Tunnel Port} {SOCKS5 Port}
```

Output:
```sh
Control port: 8888
Tunnel port: 8889
SOCKS5 port: 1081
```

#### Connect the client:
```sh
./client-linux {Server-IP} {Control Port} {Tunnel Port}
```
Or on windows:
```powershell
.\client-windows.exe {Server-IP} {Control Port} {Tunnel Port}
```

For proxychains edit `/etc/proxychains.conf` to bind to port:

```conf
[ProxyList]
socks5  127.0.0.1   {SOCKS5 Port}
```

```sh
proxychains {Command}
```


