package main

import (
	"structs"
	"unsafe"

	"github.com/ebitengine/purego"
	"github.com/ebitengine/purego/objc"
)

type id = objc.ID

type nsPoint struct {
	_    structs.HostLayout
	X, Y float64
}

type nsSize struct {
	_             structs.HostLayout
	Width, Height float64
}

type nsRect struct {
	_      structs.HostLayout
	Origin nsPoint
	Size   nsSize
}

func rect(w, h float64) nsRect { return nsRect{Size: nsSize{Width: w, Height: h}} }

var selectors = map[string]objc.SEL{}

// sel is for the main thread only, as is everything else that calls AppKit here.
func sel(name string) objc.SEL {
	s, ok := selectors[name]
	if !ok {
		s = objc.RegisterName(name)
		selectors[name] = s
	}
	return s
}

func class(name string) id {
	c := objc.GetClass(name)
	if c == 0 {
		panic("no Objective-C class " + name)
	}
	return id(c)
}

func call(obj id, selector string, args ...any) id { return obj.Send(sel(selector), args...) }

func callBool(obj id, selector string, args ...any) bool {
	return objc.Send[bool](obj, sel(selector), args...)
}

func str(s string) id { return call(class("NSString"), "stringWithUTF8String:", s) }

func goStr(s id) string {
	if s == 0 {
		return ""
	}
	return objc.Send[string](s, sel("UTF8String"))
}

func nsURL(s string) id { return call(class("NSURL"), "URLWithString:", str(s)) }

func urlString(u id) string {
	if u == 0 {
		return ""
	}
	return goStr(call(u, "absoluteString"))
}

// invokeBlock calls a block that macOS made. objc.Block.Invoke knows only blocks made in Go.
// Block layout: isa (8 bytes), flags (4), reserved (4), then the function pointer.
func invokeBlock(block objc.Block, args ...uintptr) {
	p := uintptr(block)
	base := *(*unsafe.Pointer)(unsafe.Pointer(&p))
	fn := *(*uintptr)(unsafe.Add(base, 16))
	purego.SyscallN(fn, append([]uintptr{uintptr(block)}, args...)...)
}

func pooled(fn func()) {
	pool := call(call(class("NSAutoreleasePool"), "alloc"), "init")
	defer call(pool, "drain")
	fn()
}

var (
	commonModes uintptr // kCFRunLoopCommonModes

	cgEventTapCreate        func(location, place, options uint32, mask uint64, callback, info uintptr) uintptr
	cgEventTapEnable        func(tap uintptr, enable bool)
	cgEventGetFlags         func(event uintptr) uint64
	cgEventGetIntegerValue  func(event uintptr, field uint32) int64
	cfMachPortCreateRunLoop func(allocator, port uintptr, order int) uintptr
	cfRunLoopGetMain        func() uintptr
	cfRunLoopAddSource      func(loop, source, mode uintptr)
	axIsTrusted             func() bool
	axIsTrustedWithOptions  func(options uintptr) bool
)

func loadFrameworks() {
	open := func(name string) uintptr {
		h, err := purego.Dlopen("/System/Library/Frameworks/"+name+".framework/"+name, purego.RTLD_LAZY|purego.RTLD_GLOBAL)
		if err != nil {
			panic(err)
		}
		return h
	}
	open("Cocoa")
	open("WebKit")
	cf := open("CoreFoundation")
	modes, err := purego.Dlsym(cf, "kCFRunLoopCommonModes")
	if err != nil {
		panic(err)
	}
	// CoreFoundation compares this constant by address, so an equal string does not work.
	commonModes = **(**uintptr)(unsafe.Pointer(&modes))
	app := open("ApplicationServices")
	purego.RegisterLibFunc(&cgEventTapCreate, app, "CGEventTapCreate")
	purego.RegisterLibFunc(&cgEventTapEnable, app, "CGEventTapEnable")
	purego.RegisterLibFunc(&cgEventGetFlags, app, "CGEventGetFlags")
	purego.RegisterLibFunc(&cgEventGetIntegerValue, app, "CGEventGetIntegerValueField")
	purego.RegisterLibFunc(&axIsTrusted, app, "AXIsProcessTrusted")
	purego.RegisterLibFunc(&axIsTrustedWithOptions, app, "AXIsProcessTrustedWithOptions")
	purego.RegisterLibFunc(&cfMachPortCreateRunLoop, cf, "CFMachPortCreateRunLoopSource")
	purego.RegisterLibFunc(&cfRunLoopGetMain, cf, "CFRunLoopGetMain")
	purego.RegisterLibFunc(&cfRunLoopAddSource, cf, "CFRunLoopAddSource")
}
