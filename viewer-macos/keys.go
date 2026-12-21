package main

// Key handling that does not touch macOS APIs, so that `go test` can check it on any system.

// Event types: the values are the same for CGEventType and NSEventType.
const (
	evKeyDown      = 10
	evKeyUp        = 11
	evFlagsChanged = 12
)

// Modifier flags: the same for CGEventFlags and NSEventModifierFlags.
const (
	flagCaps  = 1 << 16
	flagShift = 1 << 17
	flagCtrl  = 1 << 18
	flagAlt   = 1 << 19
	flagCmd   = 1 << 20
	flagFn    = 1 << 23
)

// Modifier bits of the viewer page (web/input.js).
const (
	modShift = 1
	modCtrl  = 2
	modAlt   = 4
	modMeta  = 8
	modCaps  = 16
)

type command int

const (
	cmdNone command = iota
	cmdToggleCapture
	cmdToggleFullscreen
	cmdToggleCmdCtrl
	cmdSendFiles
	cmdGetFiles
)

const (
	keyD = 2
	keyF = 3
	keyU = 32
	keyK = 40
	keyM = 46

	keyCapsLock = 57
)

type modKey struct {
	device  uint64 // flag of this physical key
	generic uint64 // flag of the left/right pair
	code    string
}

// Left and right keys of a pair are next to each other: the pair of i is i^1.
var modKeys = []modKey{
	{0x0001, flagCtrl, "ControlLeft"},
	{0x2000, flagCtrl, "ControlRight"},
	{0x0002, flagShift, "ShiftLeft"},
	{0x0004, flagShift, "ShiftRight"},
	{0x0020, flagAlt, "AltLeft"},
	{0x0040, flagAlt, "AltRight"},
	{0x0008, flagCmd, "MetaLeft"},
	{0x0010, flagCmd, "MetaRight"},
}

// modKeycodes maps macOS key codes to indexes in modKeys.
var modKeycodes = map[uint16]int{59: 0, 62: 1, 56: 2, 60: 3, 58: 4, 61: 5, 55: 6, 54: 7}

var modBits = map[string]int{
	"ShiftLeft": modShift, "ShiftRight": modShift,
	"ControlLeft": modCtrl, "ControlRight": modCtrl,
	"AltLeft": modAlt, "AltRight": modAlt,
	"MetaLeft": modMeta, "MetaRight": modMeta,
}

// keyEngine turns Mac key events into the key events of the viewer page.
type keyEngine struct {
	// cmdToCtrl sends the left Cmd as Ctrl. The right Cmd stays Super.
	cmdToCtrl bool
	emit      func(down bool, code string, mods int, repeat bool)

	mods [8]string         // code sent for each held entry of modKeys, or ""
	keys map[uint16]string // held keys that are not modifiers
}

func newKeyEngine(emit func(down bool, code string, mods int, repeat bool)) *keyEngine {
	return &keyEngine{emit: emit, keys: map[uint16]string{}}
}

func (e *keyEngine) modMask(flags uint64) int {
	mask := 0
	for _, code := range e.mods {
		mask |= modBits[code]
	}
	if flags&flagCaps != 0 {
		mask |= modCaps
	}
	return mask
}

func (e *keyEngine) modCount(code string) int {
	n := 0
	for _, c := range e.mods {
		if c == code {
			n++
		}
	}
	return n
}

func (e *keyEngine) releaseMod(i int, flags uint64) {
	code := e.mods[i]
	e.mods[i] = ""
	if code != "" && e.modCount(code) == 0 { // Ctrl and a remapped Cmd can share one code
		e.emit(false, code, e.modMask(flags), false)
	}
}

// modifier handles the press or release of one modifier key.
//
// Only the flag of this same key counts. We hide modifiers from macOS, and then the flags of later
// events can lack a modifier that is still held.
func (e *keyEngine) modifier(i int, flags uint64) bool {
	m := modKeys[i]
	pair := m.device | modKeys[i^1].device
	down := flags&m.device != 0
	if flags&pair == 0 && flags&m.generic != 0 { // remapping tools can set only the generic flag
		down = e.mods[i] == ""
	}
	if !down {
		if e.mods[i] == "" {
			return false // it went down before the capture, so macOS must see its release
		}
		e.releaseMod(i, flags)
		return true
	}
	if e.mods[i] != "" {
		return true
	}
	code := m.code
	if e.cmdToCtrl && code == "MetaLeft" {
		code = "ControlLeft"
	}
	first := e.modCount(code) == 0
	e.mods[i] = code
	if first {
		e.emit(true, code, e.modMask(flags), false)
	}
	return true
}

// heldFlags gives the generic flags of the modifiers that are held on the Mac keyboard.
func (e *keyEngine) heldFlags() uint64 {
	var flags uint64
	for i, code := range e.mods {
		if code != "" {
			flags |= modKeys[i].generic
		}
	}
	return flags
}

// handle processes one event while the host owns the keyboard. It returns true when macOS must not
// see the event.
func (e *keyEngine) handle(typ uint32, keycode uint16, flags uint64, repeat bool) bool {
	switch typ {
	case evFlagsChanged:
		if keycode == keyCapsLock {
			// macOS reports one event for each press, not a press and a release.
			e.emit(true, "CapsLock", e.modMask(flags), false)
			e.emit(false, "CapsLock", e.modMask(flags), false)
			return true
		}
		i, ok := modKeycodes[keycode]
		return ok && e.modifier(i, flags) // Fn/Globe stays with the Mac
	case evKeyDown:
		code, ok := keyCodes[keycode]
		if !ok {
			return false // brightness, Mission Control and other special keys
		}
		if _, held := e.keys[keycode]; !held {
			repeat = false
		}
		e.keys[keycode] = code
		e.emit(true, code, e.modMask(flags), repeat)
		return true
	case evKeyUp:
		code, held := e.keys[keycode]
		if !held {
			return false // macOS or another program got the key press
		}
		delete(e.keys, keycode)
		e.emit(false, code, e.modMask(flags), false)
		return true
	}
	return false
}

// releaseAll lets go of everything that is held on the host.
func (e *keyEngine) releaseAll() {
	for keycode, code := range e.keys {
		delete(e.keys, keycode)
		e.emit(false, code, e.modMask(0), false)
	}
	for i := range e.mods {
		e.releaseMod(i, 0)
	}
}

// localCommand finds the shortcuts that never go to the host: Ctrl+Option+Cmd and a letter.
func localCommand(typ uint32, keycode uint16, flags uint64) command {
	const all = flagCtrl | flagAlt | flagCmd
	if typ != evKeyDown || flags&(all|flagShift) != all {
		return cmdNone
	}
	switch keycode {
	case keyK:
		return cmdToggleCapture
	case keyF:
		return cmdToggleFullscreen
	case keyM:
		return cmdToggleCmdCtrl
	case keyU:
		return cmdSendFiles
	case keyD:
		return cmdGetFiles
	}
	return cmdNone
}

// keyCodes maps macOS virtual key codes (kVK_*) to KeyboardEvent.code.
var keyCodes = map[uint16]string{
	0: "KeyA", 1: "KeyS", 2: "KeyD", 3: "KeyF", 4: "KeyH", 5: "KeyG", 6: "KeyZ", 7: "KeyX",
	8: "KeyC", 9: "KeyV", 10: "IntlBackslash", 11: "KeyB", 12: "KeyQ", 13: "KeyW", 14: "KeyE",
	15: "KeyR", 16: "KeyY", 17: "KeyT", 18: "Digit1", 19: "Digit2", 20: "Digit3", 21: "Digit4",
	22: "Digit6", 23: "Digit5", 24: "Equal", 25: "Digit9", 26: "Digit7", 27: "Minus",
	28: "Digit8", 29: "Digit0", 30: "BracketRight", 31: "KeyO", 32: "KeyU", 33: "BracketLeft",
	34: "KeyI", 35: "KeyP", 36: "Enter", 37: "KeyL", 38: "KeyJ", 39: "Quote", 40: "KeyK",
	41: "Semicolon", 42: "Backslash", 43: "Comma", 44: "Slash", 45: "KeyN", 46: "KeyM",
	47: "Period", 48: "Tab", 49: "Space", 50: "Backquote", 51: "Backspace", 53: "Escape",
	65: "NumpadDecimal", 67: "NumpadMultiply", 69: "NumpadAdd", 71: "NumLock",
	75: "NumpadDivide", 76: "NumpadEnter", 78: "NumpadSubtract", 81: "NumpadEqual",
	82: "Numpad0", 83: "Numpad1", 84: "Numpad2", 85: "Numpad3", 86: "Numpad4", 87: "Numpad5",
	88: "Numpad6", 89: "Numpad7", 91: "Numpad8", 92: "Numpad9",
	93: "IntlYen", 94: "IntlRo", 95: "NumpadComma",
	96: "F5", 97: "F6", 98: "F7", 99: "F3", 100: "F8", 101: "F9", 103: "F11", 105: "F13",
	106: "F16", 107: "F14", 109: "F10", 111: "F12", 113: "F15", 114: "Insert", 115: "Home",
	116: "PageUp", 117: "Delete", 118: "F4", 119: "End", 120: "F2", 121: "PageDown", 122: "F1",
	123: "ArrowLeft", 124: "ArrowRight", 125: "ArrowDown", 126: "ArrowUp",
}
