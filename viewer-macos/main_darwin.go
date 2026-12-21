// TailRemote Viewer: a macOS window for the TailRemote web viewer that sends all shortcuts to the
// remote computer. The page is shown by the WKWebView of the system. There is no cgo, so the app
// can be built on Linux.
package main

import (
	_ "embed"
	"encoding/json"
	"fmt"
	"html"
	"log"
	"net/url"
	"os"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"strings"

	"github.com/ebitengine/purego"
	"github.com/ebitengine/purego/objc"
)

//go:embed bridge.js
var bridgeJS string

const (
	appName       = "TailRemote Viewer"
	version       = "0.2.0"
	prefAddress   = "address"
	prefCmdToCtrl = "cmdToCtrl"
	prefFolder    = "downloadFolder"
	prefKeepLocal = "keepClipboardLocal"

	utiText = "public.utf8-plain-text"
	utiHTML = "public.html"
	utiPNG  = "public.png"
	utiTIFF = "public.tiff"
	utiFile = "public.file-url"
)

type viewer struct {
	app, delegate, window, web id
	captureItem, cmdCtrlItem   id
	clipboardItem              id

	home      *url.URL
	keys      *keyEngine
	capture   bool // the user wants the host to have the keyboard
	pageWants bool // the page shows the remote screen
	tap       uintptr
	title     string
	owner     string // last logged state of the keyboard
	flagsLost bool   // logged one time

	shareClipboard bool
	clipboardCount int           // change count of the last clipboard that was handled
	downloads      map[id]string // file of each running download
}

var v = &viewer{capture: true, downloads: map[id]string{}}

func init() { runtime.LockOSThread() } // AppKit works only on the main thread

func main() {
	startLog()
	loadFrameworks()
	pooled(v.start)
	call(v.app, "run")
}

// startLog keeps errors in a file, because an app started from Finder has no terminal. Keys,
// clipboard contents and links (they have the token) must never go to the log.
func startLog() {
	home, err := os.UserHomeDir()
	if err != nil {
		return
	}
	f, err := os.OpenFile(filepath.Join(home, "Library/Logs/TailRemoteViewer.log"), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		return
	}
	log.SetOutput(f)
	_ = debug.SetCrashOutput(f, debug.CrashOptions{})
	log.Printf("start %s %s %s", version, runtime.GOARCH, runtime.Version())
}

func (v *viewer) start() {
	v.app = call(class("NSApplication"), "sharedApplication")
	call(v.app, "setActivationPolicy:", 0)
	v.delegate = call(call(id(registerDelegate()), "alloc"), "init")
	call(v.app, "setDelegate:", v.delegate)

	v.keys = newKeyEngine(func(down bool, code string, mods int, repeat bool) {
		v.eval(fmt.Sprintf("window.__trv?.key(%t,%q,%d,%t)", down, code, mods, repeat))
	})
	v.keys.cmdToCtrl = callBool(defaults(), "boolForKey:", str(prefCmdToCtrl))
	v.shareClipboard = !callBool(defaults(), "boolForKey:", str(prefKeepLocal))

	info := call(class("NSProcessInfo"), "processInfo")
	webKit := call(class("NSBundle"), "bundleForClass:", class("WKWebView"))
	log.Printf("macOS %s, WebKit %s", goStr(call(info, "operatingSystemVersionString")),
		goStr(call(webKit, "objectForInfoDictionaryKey:", str("CFBundleVersion"))))

	v.buildMenu()
	v.buildWindow()
	v.watchKeys()
	call(v.app, "activateIgnoringOtherApps:", true)
}

func defaults() id { return call(class("NSUserDefaults"), "standardUserDefaults") }

func (v *viewer) eval(js string) {
	call(v.web, "evaluateJavaScript:completionHandler:", str(js), id(0))
}

// later runs a method of the delegate after the current event. A slow key callback would make
// macOS turn the event tap off.
func (v *viewer) later(selector string) {
	call(v.delegate, "performSelector:withObject:afterDelay:", sel(selector), id(0), float64(0))
}

// Window and page

func (v *viewer) buildWindow() {
	config := call(call(class("WKWebViewConfiguration"), "alloc"), "init")
	call(config, "setMediaTypesRequiringUserActionForPlayback:", uint(0))
	call(config, "setApplicationNameForUserAgent:", str("TailRemoteViewer/"+version))
	allowAllNetworks(call(config, "preferences"))
	content := call(config, "userContentController")
	script := call(call(class("WKUserScript"), "alloc"), "initWithSource:injectionTime:forMainFrameOnly:",
		str(bridgeJS), 0, true)
	call(content, "addUserScript:", script)
	call(content, "addScriptMessageHandler:name:", v.delegate, str("viewer"))

	const titledClosableMiniaturizableResizable = 1 | 2 | 4 | 8
	frame := rect(1280, 800)
	v.window = call(call(class("NSWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:",
		frame, uint(titledClosableMiniaturizableResizable), uint(2), false)
	call(v.window, "setReleasedWhenClosed:", false)
	call(v.window, "setCollectionBehavior:", uint(1<<7)) // allows native full screen
	call(v.window, "setDelegate:", v.delegate)

	v.web = call(call(class("WKWebView"), "alloc"), "initWithFrame:configuration:", frame, config)
	call(v.web, "setNavigationDelegate:", v.delegate)
	call(v.web, "setUIDelegate:", v.delegate)
	if callBool(v.web, "respondsToSelector:", sel("setInspectable:")) {
		call(v.web, "setInspectable:", true) // Safari > Develop
	}
	call(v.window, "setContentView:", v.web)
	call(v.window, "center")
	call(v.window, "setFrameAutosaveName:", str("viewer"))
	v.refresh()
	call(v.window, "makeKeyAndOrderFront:", id(0))
	call(v.window, "makeFirstResponder:", v.web)
}

// allowAllNetworks lets WebRTC use the Tailscale interface. By default WebKit uses only the main one
// (for example Wi-Fi), to hide local addresses from web sites. This window opens only the user's own
// host. The setters are private, so check that this version of WebKit has them.
func allowAllNetworks(preferences id) {
	for _, s := range []struct {
		selector string
		value    bool
	}{
		{"_setICECandidateFilteringEnabled:", false},
		{"_setEnumeratingAllNetworkInterfacesEnabled:", true},
	} {
		ok := callBool(preferences, "respondsToSelector:", sel(s.selector))
		log.Printf("%s available: %t", s.selector, ok)
		if ok {
			call(preferences, s.selector, s.value)
		}
	}
}

func (v *viewer) load(u *url.URL) {
	target := nsURL(u.String())
	if target == 0 {
		v.alert("This is not a valid link.", "", false)
		return
	}
	v.home = u
	call(v.web, "loadRequest:", call(class("NSURLRequest"), "requestWithURL:", target))
}

func (v *viewer) showError(message string) {
	if v.home == nil {
		return
	}
	page := `<!doctype html><meta charset="utf-8"><style>body{background:#101114;color:#eee;font:16px -apple-system;` +
		`display:grid;place-content:center;height:90vh;text-align:center}a{color:#7ab4ff}</style>` +
		`<h2>Cannot open ` + html.EscapeString(v.home.Host) + `</h2><p>` + html.EscapeString(message) +
		`</p><p><a href="` + html.EscapeString(v.home.String()) + `">Try again</a></p>`
	call(v.web, "loadHTMLString:baseURL:", str(page), id(0))
}

func (v *viewer) alert(text, details string, cancel bool) bool {
	v.keys.releaseAll()
	a := call(call(class("NSAlert"), "alloc"), "init")
	defer call(a, "release")
	call(a, "setMessageText:", str(text))
	call(a, "setInformativeText:", str(details))
	call(a, "addButtonWithTitle:", str("OK"))
	if cancel {
		call(a, "addButtonWithTitle:", str("Cancel"))
	}
	return objc.Send[int](a, sel("runModal")) == 1000
}

func (v *viewer) askAddress() {
	v.keys.releaseAll()
	value := goStr(call(defaults(), "stringForKey:", str(prefAddress)))
	problem := "Paste the link that the host shows, with the token if there is one."
	for {
		a := call(call(class("NSAlert"), "alloc"), "init")
		call(a, "setMessageText:", str("Address of the remote computer"))
		call(a, "setInformativeText:", str(problem))
		call(a, "addButtonWithTitle:", str("Connect"))
		call(a, "addButtonWithTitle:", str("Cancel"))
		field := call(call(class("NSTextField"), "alloc"), "initWithFrame:", rect(420, 24))
		call(field, "setStringValue:", str(value))
		call(a, "setAccessoryView:", field)
		call(call(a, "window"), "setInitialFirstResponder:", field)
		ok := objc.Send[int](a, sel("runModal")) == 1000
		value = goStr(call(field, "stringValue"))
		call(field, "release")
		call(a, "release")
		if !ok {
			return
		}
		u, err := parseAddress(value)
		if err == nil {
			call(defaults(), "setObject:forKey:", str(u.String()), str(prefAddress))
			v.load(u)
			return
		}
		problem = err.Error()
	}
}

// Keyboard

func (v *viewer) hostHasKeys() bool {
	return v.capture && v.pageWants && v.windowActive()
}

func (v *viewer) windowActive() bool {
	return callBool(v.app, "isActive") && callBool(v.window, "isKeyWindow") && call(v.window, "attachedSheet") == 0
}

// onKey gets each key event one time: from the event tap, or from AppKit when there is no tap.
func (v *viewer) onKey(typ uint32, keycode uint16, flags uint64, repeat bool) (swallow bool) {
	if !v.windowActive() {
		v.keys.releaseAll()
		return false
	}
	if c := localCommand(typ, keycode, flags|v.keys.heldFlags()); c != cmdNone {
		v.keys.releaseAll()
		if !repeat {
			switch c {
			case cmdToggleCapture:
				v.later("trvToggleCapture:")
			case cmdToggleFullscreen:
				v.later("trvToggleFullscreen:")
			case cmdToggleCmdCtrl:
				v.later("trvToggleCmdCtrl:")
			case cmdSendFiles:
				v.later("trvSendFiles:")
			case cmdGetFiles:
				v.later("trvGetFiles:")
			}
		}
		return true
	}
	if !v.hostHasKeys() {
		v.keys.releaseAll()
		return false
	}
	if held := v.keys.heldFlags(); typ == evKeyDown && flags&held != held && !v.flagsLost {
		v.flagsLost = true
		log.Print("macOS drops the flags of hidden modifiers")
	}
	return v.keys.handle(typ, keycode, flags, repeat)
}

func (v *viewer) watchKeys() {
	// The monitor sees Cmd+Q, Cmd+W and Cmd+H before the menu and needs no permission.
	const keyEvents = 1<<evKeyDown | 1<<evKeyUp | 1<<evFlagsChanged
	monitor := objc.NewBlock(func(_ objc.Block, event id) id {
		typ := objc.Send[uint](event, sel("type"))
		repeat := typ == evKeyDown && callBool(event, "isARepeat")
		if v.onKey(uint32(typ), objc.Send[uint16](event, sel("keyCode")),
			uint64(objc.Send[uint](event, sel("modifierFlags"))), repeat) {
			return 0
		}
		return event
	})
	call(class("NSEvent"), "addLocalMonitorForEventsMatchingMask:handler:", uint64(keyEvents), monitor)

	if !axIsTrusted() {
		v.askAccessibility()
	}
	v.startTap()
	call(class("NSTimer"), "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
		float64(0.5), v.delegate, sel("trvTick:"), id(0), true)
}

func (v *viewer) askAccessibility() {
	yes := call(class("NSNumber"), "numberWithBool:", true)
	options := call(class("NSDictionary"), "dictionaryWithObject:forKey:", yes, str("AXTrustedCheckOptionPrompt"))
	axIsTrustedWithOptions(uintptr(options))
}

// startTap takes the keys before macOS does: Cmd+Tab, Cmd+Space, Ctrl+arrows and others.
func (v *viewer) startTap() {
	if v.tap != 0 || !axIsTrusted() {
		return
	}
	const (
		tapDisabledByTimeout   = 0xFFFFFFFE
		tapDisabledByUserInput = 0xFFFFFFFF
		fieldAutorepeat        = 8
		fieldKeycode           = 9
	)
	if tapCallback == 0 {
		tapCallback = purego.NewCallback(func(_ uintptr, typ uint32, event, _ uintptr) uintptr {
			result := event
			pooled(func() {
				switch typ {
				case tapDisabledByTimeout, tapDisabledByUserInput:
					log.Printf("event tap was off (%x), on again", typ)
					v.keys.releaseAll() // key releases can be lost
					cgEventTapEnable(v.tap, true)
				case evKeyDown, evKeyUp, evFlagsChanged:
					if v.onKey(typ, uint16(cgEventGetIntegerValue(event, fieldKeycode)),
						cgEventGetFlags(event), cgEventGetIntegerValue(event, fieldAutorepeat) != 0) {
						result = 0
					}
				}
			})
			return result
		})
	}
	const mask = 1<<evKeyDown | 1<<evKeyUp | 1<<evFlagsChanged
	for location := uint32(0); location <= 1 && v.tap == 0; location++ { // HID, then session
		v.tap = cgEventTapCreate(location, 0, 0, mask, tapCallback, 0)
		log.Printf("event tap at location %d: %t", location, v.tap != 0)
	}
	if v.tap == 0 {
		return
	}
	source := cfMachPortCreateRunLoop(0, v.tap, 0)
	cfRunLoopAddSource(cfRunLoopGetMain(), source, commonModes)
	cgEventTapEnable(v.tap, true)
}

var tapCallback uintptr

// refresh shows in the title who has the keyboard.
func (v *viewer) refresh() {
	owner := fmt.Sprintf("capture=%t page=%t window=%t tap=%t", v.capture, v.pageWants, v.windowActive(), v.tap != 0)
	if owner != v.owner {
		v.owner = owner
		log.Print("keys: " + owner)
	}
	title := appName
	if v.home != nil {
		title = v.home.Hostname()
		switch {
		case !v.capture:
			title += " — keys: this Mac (⌃⌥⌘K to capture)"
		case !v.pageWants:
		case v.tap == 0:
			title += " — keys: remote, except system shortcuts (allow Accessibility)"
		default:
			title += " — keys: remote (⌃⌥⌘K to release)"
		}
	}
	if title != v.title {
		v.title = title
		call(v.window, "setTitle:", str(title))
	}
	call(v.captureItem, "setState:", boolInt(v.capture))
	call(v.cmdCtrlItem, "setState:", boolInt(v.keys.cmdToCtrl))
	call(v.clipboardItem, "setState:", boolInt(v.shareClipboard))
}

func boolInt(b bool) int {
	if b {
		return 1
	}
	return 0
}

// Clipboard

func (v *viewer) onMessage(body string) {
	var m struct {
		Type     string
		Value    bool
		ID       int
		Text     string
		TextOnly bool
	}
	if json.Unmarshal([]byte(body), &m) != nil {
		return
	}
	switch m.Type {
	case "log":
		log.Printf("page: %.600q", m.Text)
	case "wants":
		v.pageWants = m.Value
		if !m.Value {
			v.keys.releaseAll()
		}
		v.refresh()
	case "read":
		if !v.windowActive() { // the page cannot look at the clipboard while you use other programs
			v.reply(m.ID, nil)
			return
		}
		v.reply(m.ID, readPasteboard(m.TextOnly))
	case "write":
		pb := call(class("NSPasteboard"), "generalPasteboard")
		call(pb, "clearContents")
		call(pb, "setString:forType:", str(strings.ReplaceAll(m.Text, "\x00", "")), str(utiText))
		v.clipboardCount = objc.Send[int](pb, sel("changeCount")) // do not send it back
		v.reply(m.ID, map[string]string{})
	}
}

// checkClipboard sends new text of the Mac clipboard to the host, so that it can be pasted there
// with the mouse too. Images and files wait for a paste shortcut or the Files menu.
func (v *viewer) checkClipboard() {
	if !v.shareClipboard || !v.pageWants || !v.windowActive() {
		return
	}
	pb := call(class("NSPasteboard"), "generalPasteboard")
	count := objc.Send[int](pb, sel("changeCount"))
	if count == v.clipboardCount {
		return
	}
	v.clipboardCount = count
	types := call(pb, "types")
	has := func(uti string) bool { return callBool(types, "containsObject:", str(uti)) }
	// Password managers mark what they copy: see nspasteboard.org.
	for _, uti := range []string{"org.nspasteboard.ConcealedType", "org.nspasteboard.TransientType", utiFile, utiPNG, utiTIFF} {
		if has(uti) {
			return
		}
	}
	if has(utiText) {
		v.eval("window.__trv?.clipboardChanged()")
	}
}

func (v *viewer) toast(text string) {
	quoted, _ := json.Marshal(text)
	v.eval(fmt.Sprintf("window.__trv?.toast(%s)", quoted))
}

func (v *viewer) reply(id int, result map[string]string) {
	data, err := json.Marshal(result)
	if err != nil {
		data = []byte("null")
	}
	v.eval(fmt.Sprintf("window.__trv?.reply(%d,%s)", id, data))
}

func readPasteboard(textOnly bool) map[string]string {
	pb := call(class("NSPasteboard"), "generalPasteboard")
	out := map[string]string{"text": goStr(call(pb, "stringForType:", str(utiText)))}
	if textOnly {
		return out
	}
	out["html"] = goStr(call(pb, "stringForType:", str(utiHTML)))
	if callBool(call(pb, "types"), "containsObject:", str(utiFile)) {
		return out // for a file from Finder the picture is only its icon
	}
	png := call(pb, "dataForType:", str(utiPNG))
	if png == 0 {
		if tiff := call(pb, "dataForType:", str(utiTIFF)); tiff != 0 {
			if rep := call(class("NSBitmapImageRep"), "imageRepWithData:", tiff); rep != 0 {
				png = call(rep, "representationUsingType:properties:", uint(4), call(class("NSDictionary"), "dictionary"))
			}
		}
	}
	if png != 0 {
		out["png"] = goStr(call(png, "base64EncodedStringWithOptions:", uint(0)))
	}
	return out
}

// downloadFolder is the folder from the settings, or Downloads if there is none or it is gone.
func downloadFolder() string {
	folder := goStr(call(defaults(), "stringForKey:", str(prefFolder)))
	if info, err := os.Stat(folder); err == nil && info.IsDir() {
		return folder
	}
	home, _ := os.UserHomeDir()
	return filepath.Join(home, "Downloads")
}

// openPanel shows the system file dialog. The result is an NSArray of NSURL, or 0 for Cancel.
func (v *viewer) openPanel(prompt string, folders, multiple bool) id {
	v.keys.releaseAll()
	p := call(class("NSOpenPanel"), "openPanel")
	call(p, "setCanChooseDirectories:", folders)
	call(p, "setCanCreateDirectories:", folders)
	call(p, "setCanChooseFiles:", !folders)
	call(p, "setAllowsMultipleSelection:", multiple)
	call(p, "setPrompt:", str(prompt))
	if folders {
		call(p, "setDirectoryURL:", fileURL(downloadFolder()))
	}
	if objc.Send[int](p, sel("runModal")) != 1 {
		return 0
	}
	return call(p, "URLs")
}

func fileURL(path string) id { return call(class("NSURL"), "fileURLWithPath:", str(path)) }

func (v *viewer) chooseFolder() {
	urls := v.openPanel("Choose", true, false)
	if urls == 0 {
		return
	}
	if path := goStr(call(call(urls, "firstObject"), "path")); path != "" {
		call(defaults(), "setObject:forKey:", str(path), str(prefFolder))
		v.toast("Received files go to " + path)
	}
}

func downloadPath(folder, name string) string {
	name = filepath.Base(name)
	ext := filepath.Ext(name)
	path := filepath.Join(folder, name)
	for i := 2; ; i++ {
		if _, err := os.Lstat(path); err != nil {
			return path
		}
		path = filepath.Join(folder, fmt.Sprintf("%s %d%s", strings.TrimSuffix(name, ext), i, ext))
	}
}

// Menu

func (v *viewer) buildMenu() {
	const cmd, ctrlOptCmd = flagCmd, flagCtrl | flagAlt | flagCmd
	bar := call(call(class("NSMenu"), "alloc"), "init")
	menu := func(title string) id {
		item := call(call(class("NSMenuItem"), "alloc"), "init")
		m := call(call(class("NSMenu"), "alloc"), "initWithTitle:", str(title))
		call(item, "setSubmenu:", m)
		call(bar, "addItem:", item)
		return m
	}
	// Without a target, the active view or the app gets the action.
	add := func(m id, title, action, key string, mods uint, target id) id {
		item := call(m, "addItemWithTitle:action:keyEquivalent:", str(title), sel(action), str(key))
		if key != "" {
			call(item, "setKeyEquivalentModifierMask:", mods)
		}
		if target != 0 {
			call(item, "setTarget:", target)
		}
		return item
	}
	separator := func(m id) { call(m, "addItem:", call(class("NSMenuItem"), "separatorItem")) }

	m := menu(appName)
	add(m, "Hide", "hide:", "h", cmd, 0)
	separator(m)
	add(m, "Quit", "terminate:", "q", cmd, 0)

	m = menu("Connection")
	add(m, "Open Address…", "trvOpenAddress:", "l", cmd, v.delegate)
	add(m, "Reload", "trvReload:", "r", cmd, v.delegate)

	m = menu("Edit")
	add(m, "Cut", "cut:", "x", cmd, 0)
	add(m, "Copy", "copy:", "c", cmd, 0)
	add(m, "Paste", "paste:", "v", cmd, 0)
	add(m, "Select All", "selectAll:", "a", cmd, 0)
	separator(m)
	v.clipboardItem = add(m, "Share Clipboard Automatically", "trvToggleClipboard:", "", 0, v.delegate)

	m = menu("Files")
	add(m, "Send Files to Remote…", "trvSendFiles:", "u", ctrlOptCmd, v.delegate)
	add(m, "Get Files from Remote…", "trvGetFiles:", "d", ctrlOptCmd, v.delegate)
	separator(m)
	add(m, "Folder for Received Files…", "trvChooseFolder:", "", 0, v.delegate)
	add(m, "Show Received Files", "trvShowFolder:", "", 0, v.delegate)

	m = menu("Keyboard")
	v.captureItem = add(m, "Send All Keys to Remote", "trvToggleCapture:", "k", ctrlOptCmd, v.delegate)
	v.cmdCtrlItem = add(m, "Left ⌘ Works as Ctrl", "trvToggleCmdCtrl:", "m", ctrlOptCmd, v.delegate)
	separator(m)
	add(m, "Allow System Shortcuts (Accessibility)…", "trvAccessibility:", "", 0, v.delegate)

	m = menu("Window")
	add(m, "Full Screen", "trvToggleFullscreen:", "f", ctrlOptCmd, v.delegate)
	add(m, "Minimize", "performMiniaturize:", "m", cmd, 0)
	add(m, "Close", "performClose:", "w", cmd, 0)

	call(v.app, "setMainMenu:", bar)
}

// Delegate: the app, the window, the page and the menu all call this one object.

func registerDelegate() objc.Class {
	type sender = id
	method := func(selector string, fn any) objc.MethodDef {
		return objc.MethodDef{Cmd: sel(selector), Fn: fn}
	}
	action := func(selector string, fn func()) objc.MethodDef {
		return method(selector, func(_ id, _ objc.SEL, _ sender) { fn() })
	}
	const (
		policyCancel   = 0
		policyAllow    = 1
		policyDownload = 2
	)
	failed := func(_ id, _ objc.SEL, _, _, err id) {
		code := objc.Send[int](err, sel("code"))
		log.Printf("page load failed: code %d", code)
		if code == -999 || code == 102 { // stopped by a newer load, or became a download
			return
		}
		v.showError(goStr(call(err, "localizedDescription")))
	}
	openOutside := func(target string) {
		if isWebLink(target) {
			call(call(class("NSWorkspace"), "sharedWorkspace"), "openURL:", nsURL(target))
		}
	}

	c, err := objc.RegisterClass("TRVDelegate", objc.GetClass("NSObject"), nil, nil, []objc.MethodDef{
		action("applicationDidFinishLaunching:", func() {
			if len(os.Args) > 1 {
				if u, err := parseAddress(os.Args[1]); err == nil {
					v.load(u)
					return
				}
			}
			if u, err := parseAddress(goStr(call(defaults(), "stringForKey:", str(prefAddress)))); err == nil {
				v.load(u)
				return
			}
			v.later("trvOpenAddress:")
		}),
		method("applicationShouldTerminateAfterLastWindowClosed:", func(_ id, _ objc.SEL, _ sender) bool { return true }),
		action("applicationWillTerminate:", func() { v.keys.releaseAll() }),
		action("applicationDidResignActive:", func() { v.keys.releaseAll() }),
		action("windowDidResignKey:", func() { v.keys.releaseAll() }),

		action("trvTick:", func() { v.startTap(); v.refresh(); v.checkClipboard() }),
		action("trvOpenAddress:", v.askAddress),
		action("trvReload:", func() {
			if v.home != nil {
				v.load(v.home)
			}
		}),
		action("trvToggleCapture:", func() {
			v.keys.releaseAll()
			v.capture = !v.capture
			v.refresh()
		}),
		action("trvToggleCmdCtrl:", func() {
			v.keys.releaseAll()
			v.keys.cmdToCtrl = !v.keys.cmdToCtrl
			call(defaults(), "setBool:forKey:", v.keys.cmdToCtrl, str(prefCmdToCtrl))
			v.refresh()
		}),
		action("trvToggleClipboard:", func() {
			v.shareClipboard = !v.shareClipboard
			call(defaults(), "setBool:forKey:", !v.shareClipboard, str(prefKeepLocal))
			v.refresh()
		}),
		action("trvSendFiles:", func() { v.eval("window.__trv?.sendFiles()") }),
		action("trvGetFiles:", func() { v.eval("window.__trv?.getFiles()") }),
		action("trvChooseFolder:", v.chooseFolder),
		action("trvShowFolder:", func() {
			call(call(class("NSWorkspace"), "sharedWorkspace"), "openURL:", fileURL(downloadFolder()))
		}),
		method("webView:runOpenPanelWithParameters:initiatedByFrame:completionHandler:",
			func(_ id, _ objc.SEL, _, parameters, _ id, done objc.Block) {
				invokeBlock(done, uintptr(v.openPanel("Send", false, callBool(parameters, "allowsMultipleSelection"))))
			}),
		action("trvToggleFullscreen:", func() { call(v.window, "toggleFullScreen:", id(0)) }),
		action("trvAccessibility:", func() {
			if axIsTrusted() {
				v.alert("Accessibility is allowed.", "System shortcuts go to the remote computer.", false)
				return
			}
			v.askAccessibility()
			call(call(class("NSWorkspace"), "sharedWorkspace"), "openURL:",
				nsURL("x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"))
		}),

		method("userContentController:didReceiveScriptMessage:", func(_ id, _ objc.SEL, _, message id) {
			body := call(message, "body")
			if callBool(call(message, "frameInfo"), "isMainFrame") &&
				callBool(body, "isKindOfClass:", class("NSString")) {
				v.onMessage(goStr(body))
			}
		}),
		method("webView:decidePolicyForNavigationAction:decisionHandler:", func(_ id, _ objc.SEL, _, action id, decide objc.Block) {
			target := urlString(call(call(action, "request"), "URL"))
			switch {
			case !staysInApp(target, v.home):
				invokeBlock(decide, policyCancel)
				openOutside(target)
			case callBool(action, "shouldPerformDownload"):
				invokeBlock(decide, policyDownload)
			default:
				invokeBlock(decide, policyAllow)
			}
		}),
		method("webView:createWebViewWithConfiguration:forNavigationAction:windowFeatures:",
			func(_ id, _ objc.SEL, _, _, action, _ id) id {
				openOutside(urlString(call(call(action, "request"), "URL")))
				return 0
			}),
		method("webView:didStartProvisionalNavigation:", func(_ id, _ objc.SEL, _, _ id) {
			v.pageWants = false
			v.keys.releaseAll()
			v.refresh()
		}),
		method("webView:didFinishNavigation:", func(_ id, _ objc.SEL, _, _ id) { log.Print("page loaded") }),
		method("webView:didFailProvisionalNavigation:withError:", failed),
		method("webView:didFailNavigation:withError:", failed),
		action("webViewWebContentProcessDidTerminate:", func() {
			log.Print("the web process stopped, reload")
			v.pageWants = false
			if v.home != nil {
				v.load(v.home)
			}
		}),
		method("webView:runJavaScriptAlertPanelWithMessage:initiatedByFrame:completionHandler:",
			func(_ id, _ objc.SEL, _, message, _ id, done objc.Block) {
				v.alert(goStr(message), "", false)
				invokeBlock(done)
			}),
		method("webView:runJavaScriptConfirmPanelWithMessage:initiatedByFrame:completionHandler:",
			func(_ id, _ objc.SEL, _, message, _ id, done objc.Block) {
				invokeBlock(done, uintptr(boolInt(v.alert(goStr(message), "", true))))
			}),

		method("webView:navigationAction:didBecomeDownload:", func(self id, _ objc.SEL, _, _, download id) {
			call(download, "setDelegate:", self)
		}),
		method("download:decideDestinationUsingResponse:suggestedFilename:completionHandler:",
			func(_ id, _ objc.SEL, download, _, name id, done objc.Block) {
				path := downloadPath(downloadFolder(), goStr(name))
				v.downloads[download] = path
				invokeBlock(done, uintptr(fileURL(path)))
			}),
		method("downloadDidFinish:", func(_ id, _ objc.SEL, download id) {
			path := v.downloads[download]
			delete(v.downloads, download)
			v.toast("Saved: " + path)
		}),
		method("download:didFailWithError:resumeData:", func(_ id, _ objc.SEL, download, err, _ id) {
			delete(v.downloads, download)
			v.alert("The download failed.", goStr(call(err, "localizedDescription")), false)
		}),
	})
	if err != nil {
		panic(err)
	}
	return c
}
