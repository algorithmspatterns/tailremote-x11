# TailRemote Viewer for macOS (trial)

A small app that opens the TailRemote link in its own window and sends the shortcuts that a browser
or macOS usually takes (Cmd+W, Cmd+Q, Cmd+Tab, Cmd+Space, Ctrl+arrows) to the remote computer. The
page and the video run in the WebKit of the system.

**Status:** built and unit-tested on Linux. On a Mac it is still in trial.

## Build

`./build.sh` (Intel) or `./build.sh arm64`. It works on Linux: no Xcode and no cgo. The result is a
zip in `dist/`.

## Install (macOS 13 or later)

1. Copy the zip to the Mac and unpack it.
2. In Terminal: `bash <unpacked folder>/install.command`. The app goes to `~/Applications`.
3. Paste the link that the host shows.
4. Allow the app in System Settings > Privacy & Security > Accessibility. Without this, macOS keeps
   the system shortcuts (Cmd+Tab, Cmd+Space); the others already work. Do it again after an update.

## Keys

| Keys | Action |
|---|---|
| Ctrl+Option+Cmd+K | give the keyboard back to the Mac, or to the remote computer again |
| Ctrl+Option+Cmd+F | full screen |
| Ctrl+Option+Cmd+M | left Cmd works as Ctrl; right Cmd stays Super |
| Ctrl+Option+Cmd+U | send files to the remote computer |
| Ctrl+Option+Cmd+D | get files from the remote computer |

By default Cmd is Super. The window title shows who has the keyboard. The Mac gets the keys when the
window is not active, or when a text field or a settings panel of the page is open. Fn/Globe,
brightness and volume always stay with the Mac. The keyboard layout is the one of the remote computer.

## Clipboard and files

- Text that you copy on one computer can be pasted on the other. Text from the Mac goes to the remote
  computer when the window becomes active. Turn this off with Edit > Share Clipboard Automatically;
  then it goes only with Ctrl+V. Items that a password manager marks as secret are not sent
  automatically.
- An image from the Mac goes with Ctrl+V. Images copied on the remote computer do not come to the Mac.
- Files > Send Files to Remote puts files in `Downloads` of the remote computer. You can also drag them
  into the window.
- Files > Get Files from Remote opens a file dialog on the remote screen (Linux X11 host with
  `zenity`). The files go to the folder from Files > Folder for Received Files.
- Files copied in a file manager of the remote computer are offered with a Download button.

## Good to know

- WebRTC can use all network interfaces of the Mac. Without this WebKit may not find Tailscale. It is a
  private WebKit setting, so a macOS update can remove it.
- The page can read the Mac clipboard while the window is active. Open only your own hosts.
- The link, with its token, is kept in the preferences of the app.
- Files copied in Finder paste as their name. Use the Files menu to send them.
- Log: `~/Library/Logs/TailRemoteViewer.log`. It has connection details, but no keys,
  clipboard contents, links or addresses.
