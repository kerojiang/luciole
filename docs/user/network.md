# Network folders

Browse SFTP, SMB, FTP/FTPS, WebDAV and NFS locations as ordinary folders. Network access needs your system's GVfs services and the matching protocol backend; see [optional features](installation.md#optional-features).

## Open a network address

Press `Ctrl+L`, enter an address and press `Enter`. You can also open a saved network place. If the location is not mounted, Luciole asks the installed GIO/GVfs provider to connect and then opens the folder.

| Protocol | Address |
| --- | --- |
| SMB | `smb://server/share` |
| SFTP | `sftp://user@server/home/user` (`ssh://` is an alias) |
| FTP | `ftp://user@server/path`, `ftps://user@server/path` (explicit TLS) or `ftpis://user@server/path` (implicit TLS) |
| WebDAV | `dav://server/path` (HTTP) or `davs://server/path` (HTTPS); `webdav://` and `webdavs://` are accepted as aliases |
| NFS | `nfs://server/export/path` |

Encode spaces as `%20` and never put passwords in addresses. You can open an SMB server address (`smb://server/`) and activate one of its listed shares. The mounted share becomes visible to other applications in the same desktop session.

Open network folders check for changes automatically while visible, and operations done in Luciole update open panes immediately. Use **Refresh** (`F5`) to reload immediately.

## Connect over SFTP

```text
sftp://user@server/home/user
sftp://user@server:2222/path/to/folder
```

Replace the username, server, port and path with your own. Omit the port to use 22.

The path belongs to the server's SFTP filesystem, which a restricted server may root differently from its SSH shell. GVfs also accepts `ssh://` as an alias; it opens files, not a terminal. The server must offer the SFTP subsystem.

## Connect over SMB

```text
smb://server/share
smb://server:445/share/folder
```

Open `smb://server/` to list shares offered by the server. Usernames, domains and passwords are asked for when the server requires them; **Guest** signs in anonymously when the server allows it.

## Connect over FTP and FTPS

```text
ftp://user@server/path
ftps://user@server:21/path
ftpis://user@server:990/path
```

Plain FTP is not encrypted. `ftps://` uses explicit TLS and `ftpis://` uses implicit TLS; both need `glib-networking` for the TLS connection. Omit the port to use each protocol's default port (21 for FTP and FTPS, 990 for FTPSIS).

## Connect over WebDAV

```text
dav://server/path
davs://server/path
```

Use `dav://` for HTTP and `davs://` for HTTPS. GVfs serves WebDAV under these scheme names; entering `webdav://` or `webdavs://` opens the matching `dav://` or `davs://` location.

## Connect over NFS

```text
nfs://server/export
nfs://server/export/subfolder
nfs://[2001:db8::1]/export
```

Enter the server and its exported path. The path must belong to an export the server offers to this client; a server root without an export path cannot be browsed. NFS through GVfs uses libnfs and does not ask for a username or password; the server's export rules and the permissions of your session's user and group decide access.

Direct `nfs://` access needs the GVfs NFS backend (`gvfsd-nfs` and `nfs.mount`, commonly in a separate `gvfs-nfs` package). Separate from this, NFS shares mounted by the system also work as local paths; see [NFS and SMB automounts](#use-nfs-and-smb-automounts).

## Log in

When the server asks for login, enter the username, domain and password, or choose **Guest** if the server offers anonymous access. A rejected password can bring another prompt. **Cancel** stops the attempt; refresh or open the address again to retry.

GVfs handles passwords, SSH keys and the SSH agent of your session. On first connection, verify the server's identity through a trusted source before accepting it. An existing authenticated mount or usable key opens without a prompt.

Credentials go to GIO for the session and are not saved in Luciole settings or bookmarks.

## Browse the Network entry

Open **Network** in the sidebar, or enter `network:///`, to see servers found on your network. Servers appear as Luciole finds them. You can open a server while the status bar still shows **Finding network locations…**. `Ctrl+Enter` and middle-click open a discovered server in a new tab.

Luciole finds SMB computers with its built-in WS-Discovery client, plus DNS-SD through GVfs and Avahi when available. The DNS-SD listing includes advertised FTP, SFTP, WebDAV, SMB and NFS file services. An advertised NFS service appears only when it includes a share path; enter other NFS exports directly. No external helper is needed. Discovery runs only while Network is open and does not ask for credentials. **Refresh** retries it.

Alongside multicast discovery, Luciole probes the local IPv4 subnet (the /24 block of each active interface) for file servers that do not advertise themselves:

| Protocol | Probed port | Confirmation |
| --- | --- | --- |
| SMB | 445 | TCP connection |
| FTP | 21 | TCP connection |
| SFTP | 22 | TCP connection and an `SSH-` server banner |
| WebDAV | 80 (HTTP) and 443 (HTTPS) | `OPTIONS /` reply with a `DAV:` header, even for an authorization error |
| NFS | 2049 | TCP connection, then export paths from the server's rpcbind/mount service; each export is listed separately |

The probe uses only these standard ports; a server on a non-standard port (for example WebDAV on 5005 or 5006) is not detected automatically, so open its address directly. Services already reported by WS-Discovery or DNS-SD are not listed twice when they share the same host and protocol. The probe sends only connection attempts and WebDAV `OPTIONS` requests, sends no credentials, and stops as soon as the Network entry closes.

A server may not appear because it does not advertise itself, uses another port or subnet, is filtered by a firewall, or multicast is filtered. Enter its address or use a saved network place instead. To hide the entry, see [sidebar](sidebar.md#show-or-hide-network).

## Use NFS and SMB automounts

Open an NFS or SMB share from the sidebar or enter its local mount path. systemd mounts it from your fstab entry or native automount unit, even without `user` in fstab. The share stays in the sidebar while idle. These shares use the kernel mount and appear as local paths, separately from direct `smb://`, `nfs://`, `sftp://`, `ftp://` and WebDAV locations.

The fstab options `x-gvfs-show`, `x-gvfs-hide` and `x-gvfs-name` control whether and how a share appears; see [sidebar](sidebar.md#use-drives).

If the automount is stopped or the server is unreachable, Luciole shows an error. File operations, program launches and terminal actions on the share fail the same way instead of using the local folder beneath it.

Permanent deletion refuses a folder that contains a mount point, including a share's, and recursive permission changes skip mounted subtrees.

## Copy and move over the network

Mounted SFTP, SMB, FTP/FTPS, WebDAV and NFS locations support copy and move through the installed GVfs backends. A move within one server is a rename on the server when its backend supports renaming, so the data is not copied; if the server cannot rename, Luciole copies the item and then removes the original. Some servers cannot keep symbolic links, raw filename bytes or every metadata field. Read-only targets, conflicts, disconnects and partial moves are reported as explicit outcomes. See [file operations](file-operations.md).

## Fix "Operation not supported"

An immediate **Operation not supported** error without a login prompt usually means no GVfs backend handles that protocol. Luciole tells you when the scheme is not available. A backend that is present can still reject an operation, and its own error is shown.

1. Install your distribution's GVfs service and protocol backends, then restart Luciole.
2. Arch Linux and Fedora provide SFTP in `gvfs`. Debian also needs `gvfs-backends`. An SSH client alone is not enough.
3. SMB needs the GVfs SMB backend (`gvfs-smb` on Arch and Fedora). WebDAV needs `gvfsd-dav`; FTP, FTPS and FTPSIS need `gvfsd-ftp`; NFS needs `gvfsd-nfs` and libnfs, packaged as `gvfs-nfs` on Arch and Fedora and included in `gvfs-backends` on Debian and its derivatives.
4. Secure WebDAV (`davs://`) and FTPS need `glib-networking` for TLS.
5. On NixOS, set `services.gvfs.enable = true;` in your system configuration and rebuild. See [NixOS installation](installation.md#nixos).
6. Make sure a session D-Bus connection is available and your launcher does not set `GIO_USE_VFS=local`, which disables remote access.

See the [packaging requirements](../../PACKAGING.md#gvfs-and-trash) for the full list.

## Test the system provider

In a terminal in the same desktop session, run these with your address:

```sh
gio mount 'sftp://user@server:2222/path/to/folder'
gio list 'sftp://user@server:2222/path/to/folder'
```

The same commands accept `smb://server/share`, `ftp://user@server/path`, `dav://server/path` and `nfs://server/export`. If they fail too, include their error when reporting the problem. If they work while Luciole fails, report how Luciole was installed and launched, its version and its exact error.
