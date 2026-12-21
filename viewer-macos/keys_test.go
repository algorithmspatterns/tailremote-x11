package main

import (
	"fmt"
	"reflect"
	"testing"
)

const (
	lCmd   = flagCmd | 0x08
	rCmd   = flagCmd | 0x10
	lCtrl  = flagCtrl | 0x01
	lShift = flagShift | 0x02
)

func recorder(cmdToCtrl bool) (*keyEngine, *[]string) {
	var log []string
	e := newKeyEngine(func(down bool, code string, mods int, repeat bool) {
		s := "-"
		if down {
			s = "+"
		}
		if repeat {
			s = "r"
		}
		log = append(log, fmt.Sprintf("%s%s/%d", s, code, mods))
	})
	e.cmdToCtrl = cmdToCtrl
	return e, &log
}

func expect(t *testing.T, got *[]string, want ...string) {
	t.Helper()
	if !reflect.DeepEqual(*got, want) {
		t.Fatalf("got  %v\nwant %v", *got, want)
	}
}

func TestCmdTabGoesToHostAsSuper(t *testing.T) {
	e, log := recorder(false)
	for _, swallowed := range []bool{
		e.handle(evFlagsChanged, 55, lCmd, false),
		e.handle(evKeyDown, 48, lCmd, false),
		e.handle(evKeyDown, 48, lCmd, true),
		e.handle(evKeyUp, 48, lCmd, false),
		e.handle(evFlagsChanged, 55, 0, false),
	} {
		if !swallowed {
			t.Fatal("macOS saw a captured key")
		}
	}
	expect(t, log, "+MetaLeft/8", "+Tab/8", "rTab/8", "-Tab/8", "-MetaLeft/0")
}

func TestCmdAsCtrl(t *testing.T) {
	e, log := recorder(true)
	e.handle(evFlagsChanged, 55, lCmd, false)
	e.handle(evKeyDown, 17, lCmd, false)
	e.handle(evKeyUp, 17, lCmd, false)
	e.handle(evFlagsChanged, 55, 0, false)
	e.handle(evFlagsChanged, 54, rCmd, false)
	e.handle(evFlagsChanged, 54, 0, false)
	expect(t, log, "+ControlLeft/2", "+KeyT/2", "-KeyT/2", "-ControlLeft/0", "+MetaRight/8", "-MetaRight/0")
}

func TestCtrlAndRemappedCmdTogether(t *testing.T) {
	e, log := recorder(true)
	e.handle(evFlagsChanged, 59, lCtrl, false)
	e.handle(evFlagsChanged, 55, lCtrl|lCmd, false)
	e.handle(evFlagsChanged, 59, lCmd, false)
	expect(t, log, "+ControlLeft/2")
	e.handle(evFlagsChanged, 55, 0, false)
	expect(t, log, "+ControlLeft/2", "-ControlLeft/0")
}

// macOS can drop the flag of a modifier that we hide from it.
func TestShortcutWhenLaterEventsHaveNoFlags(t *testing.T) {
	e, log := recorder(false)
	e.handle(evFlagsChanged, 59, lCtrl, false)
	e.handle(evFlagsChanged, 56, lShift, false)
	if e.heldFlags() != flagCtrl|flagShift {
		t.Fatalf("held flags %x", e.heldFlags())
	}
	e.handle(evKeyDown, 8, 0, false)
	e.handle(evKeyUp, 8, 0, false)
	e.handle(evFlagsChanged, 56, 0, false)
	e.handle(evFlagsChanged, 59, 0, false)
	expect(t, log, "+ControlLeft/2", "+ShiftLeft/3", "+KeyC/3", "-KeyC/3", "-ShiftLeft/2", "-ControlLeft/0")
}

func TestLeftAndRightOfOnePair(t *testing.T) {
	e, log := recorder(false)
	e.handle(evFlagsChanged, 55, lCmd, false)
	e.handle(evFlagsChanged, 54, lCmd|rCmd, false)
	e.handle(evFlagsChanged, 55, rCmd, false)
	e.handle(evFlagsChanged, 54, 0, false)
	expect(t, log, "+MetaLeft/8", "+MetaRight/8", "-MetaLeft/8", "-MetaRight/0")
}

func TestGenericFlagOnly(t *testing.T) {
	e, log := recorder(false)
	e.handle(evFlagsChanged, 56, flagShift, false)
	e.handle(evKeyDown, 0, flagShift, false)
	e.handle(evFlagsChanged, 56, 0, false)
	expect(t, log, "+ShiftLeft/1", "+KeyA/1", "-ShiftLeft/0")
}

func TestCapsLockIsOneTap(t *testing.T) {
	e, log := recorder(false)
	e.handle(evFlagsChanged, keyCapsLock, flagCaps, false)
	e.handle(evFlagsChanged, keyCapsLock, 0, false)
	expect(t, log, "+CapsLock/16", "-CapsLock/16", "+CapsLock/0", "-CapsLock/0")
}

func TestForeignEventsPass(t *testing.T) {
	e, log := recorder(false)
	if e.handle(evFlagsChanged, 63, flagFn, false) {
		t.Fatal("Fn must stay with the Mac")
	}
	if e.handle(evKeyUp, 48, 0, false) {
		t.Fatal("swallowed the release of a key that was not pressed here")
	}
	if e.handle(evFlagsChanged, 55, 0, false) {
		t.Fatal("swallowed the release of a Cmd that macOS saw go down")
	}
	if e.handle(evKeyDown, 160, 0, false) {
		t.Fatal("swallowed an unknown key")
	}
	if len(*log) != 0 {
		t.Fatalf("sent %v", *log)
	}
}

func TestReleaseAll(t *testing.T) {
	e, log := recorder(false)
	e.handle(evFlagsChanged, 56, lShift, false)
	e.handle(evKeyDown, 0, lShift, false)
	*log = nil
	e.releaseAll()
	e.releaseAll()
	expect(t, log, "-KeyA/1", "-ShiftLeft/0")
}

func TestLocalCommands(t *testing.T) {
	const all = flagCtrl | flagAlt | flagCmd
	for _, c := range []struct {
		key   uint16
		flags uint64
		want  command
	}{
		{keyK, all, cmdToggleCapture},
		{keyF, all | flagCaps, cmdToggleFullscreen},
		{keyM, all, cmdToggleCmdCtrl},
		{keyU, all, cmdSendFiles},
		{keyD, all, cmdGetFiles},
		{keyK, all | flagShift, cmdNone},
		{keyK, flagCmd, cmdNone},
		{0, all, cmdNone},
	} {
		if got := localCommand(evKeyDown, c.key, c.flags); got != c.want {
			t.Errorf("key %d flags %x: got %d want %d", c.key, c.flags, got, c.want)
		}
	}
}
