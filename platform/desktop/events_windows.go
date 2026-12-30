package main

import (
	"fmt"
	"sync/atomic"
	"unsafe"

	"github.com/lxn/win"
	"github.com/wailsapp/go-webview2/pkg/edge"
	"golang.org/x/sys/windows"
)

// pkg/edge exposes the controller but does not wrap navigation-start or popup
// events. Keep the missing WebView2.h ABI surface here, using edge.ComProc for
// the calls. The slots begin with IUnknown (QueryInterface/AddRef/Release).
type comObject struct{ table *[45]edge.ComProc }

const (
	addNavigation      = 7  // ICoreWebView2::add_NavigationStarting
	addFrameNavigation = 17 // ICoreWebView2::add_FrameNavigationStarting
	addPopup           = 44 // ICoreWebView2::add_NewWindowRequested

	firstProperty      = 3 // Uri, or IsSuccess for NavigationCompleted
	webErrorStatus     = 4
	cancelNavigation   = 8  // NavigationStartingEventArgs::put_Cancel
	popupHandled       = 6  // NewWindowRequestedEventArgs::put_Handled
	popupUserInitiated = 8  // NewWindowRequestedEventArgs::get_IsUserInitiated
	operationCanceled  = 14 // COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED
	closeController    = 24 // ICoreWebView2Controller::Close
)

type eventHandler struct {
	table   *[4]uintptr
	id      windows.GUID
	refs    atomic.Uint32
	onEvent func(*comObject) uintptr
}

var unknownID = windows.GUID{Data4: [8]byte{0xc0, 0, 0, 0, 0, 0, 0, 0x46}}

var eventTable = [4]uintptr{
	windows.NewCallback(func(h *eventHandler, id *windows.GUID, result **eventHandler) uintptr {
		*result = nil
		if *id != h.id && *id != unknownID {
			return 0x80004002
		} // E_NOINTERFACE
		h.refs.Add(1)
		*result = h
		return 0
	}),
	windows.NewCallback(func(h *eventHandler) uintptr { return uintptr(h.refs.Add(1)) }),
	windows.NewCallback(func(h *eventHandler) uintptr { return uintptr(h.refs.Add(^uint32(0))) }),
	windows.NewCallback(func(h *eventHandler, _ uintptr, args *comObject) uintptr {
		return h.onEvent(args)
	}),
}

// The window holds the event handlers for the entire lifetime of the view.
func (v *winView) attachEvents(raw *edge.ICoreWebView2) error {
	core := (*comObject)(unsafe.Pointer(raw))
	for _, spec := range []struct {
		slot     int
		guid     string
		callback func(*comObject) uintptr
	}{
		{addNavigation, "{9adbe429-f36d-432b-9ddc-f8881fbd76e3}", v.beforeNavigate},
		{addFrameNavigation, "{9adbe429-f36d-432b-9ddc-f8881fbd76e3}", v.beforeNavigate},
		{addPopup, "{d4c185fe-c81c-4989-97af-2d3fa7ab5651}", v.openPopup},
	} {
		id, err := windows.GUIDFromString(spec.guid)
		if err != nil {
			return err
		}
		handler := &eventHandler{table: &eventTable, id: id, onEvent: spec.callback}
		handler.refs.Store(1)
		v.handlers = append(v.handlers, handler)
		var token int64
		hr, _, _ := core.table[spec.slot].Call(uintptr(unsafe.Pointer(core)),
			uintptr(unsafe.Pointer(handler)), uintptr(unsafe.Pointer(&token)))
		if hr != 0 {
			return fmt.Errorf("无法设置 WebView2 导航规则 (%x)", hr)
		}
	}
	return nil
}

func (args *comObject) uri() string {
	var value *uint16
	hr, _, _ := args.table[firstProperty].Call(uintptr(unsafe.Pointer(args)), uintptr(unsafe.Pointer(&value)))
	if hr != 0 || value == nil {
		return ""
	}
	defer windows.CoTaskMemFree(unsafe.Pointer(value))
	return windows.UTF16PtrToString(value)
}

func (args *comObject) getInt(slot int) int32 {
	var value int32
	hr, _, _ := args.table[slot].Call(uintptr(unsafe.Pointer(args)), uintptr(unsafe.Pointer(&value)))
	if hr != 0 {
		return 0
	}
	return value
}

func (v *winView) beforeNavigate(args *comObject) uintptr {
	to := args.uri()
	if v.allows(to) {
		v.recovering = false
		return 0
	}
	if v.recovering && to == "about:blank" {
		return 0
	}
	hr, _, _ := args.table[cancelNavigation].Call(uintptr(unsafe.Pointer(args)), 1)
	if !v.loaded {
		win.PostMessage(v.hwnd, showRecovery, 0, 0)
	}
	return hr
}

func (v *winView) openPopup(args *comObject) uintptr {
	hr, _, _ := args.table[popupHandled].Call(uintptr(unsafe.Pointer(args)), 1)
	if hr == 0 && args.getInt(popupUserInitiated) != 0 {
		if to := args.uri(); v.externalLink(to) {
			win.ShellExecute(v.hwnd, wide("open"), wide(to), nil, nil, win.SW_SHOWNORMAL)
		}
	}
	return hr
}

func (v *winView) navigationCompleted(_ *edge.ICoreWebView2, raw *edge.ICoreWebView2NavigationCompletedEventArgs) {
	args := (*comObject)(unsafe.Pointer(raw))
	if args.getInt(firstProperty) != 0 {
		if !v.recovering {
			v.loaded = true
		}
	} else if args.getInt(webErrorStatus) != operationCanceled {
		win.PostMessage(v.hwnd, showRecovery, 0, 0)
	}
}
