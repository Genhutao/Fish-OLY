package main

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"unsafe"

	"github.com/lxn/win"
	"github.com/wailsapp/go-webview2/pkg/edge"
	"golang.org/x/sys/windows"
)

const showRecovery = win.WM_APP + 1

type winView struct {
	*edge.Chromium
	site
	hwnd                      win.HWND
	ready, loaded, recovering bool
	handlers                  []*eventHandler
}

func wide(text string) *uint16 {
	str, _ := windows.UTF16PtrFromString(text)
	return str
}

func showError(err error) {
	fmt.Fprintln(os.Stderr, err)
	win.MessageBox(0, wide(err.Error()), wide(title), win.MB_OK|win.MB_ICONERROR)
}

func runWindow(s site) error {
	if hr := win.CoInitializeEx(nil, win.COINIT_APARTMENTTHREADED); int32(hr) < 0 {
		return fmt.Errorf("Windows 图形组件初始化失败 (%x)", hr)
	}
	defer win.CoUninitialize()
	user32 := windows.NewLazySystemDLL("user32.dll")
	user32.NewProc("SetProcessDPIAware").Call()
	v := &winView{Chromium: edge.NewChromium(), site: s}
	class := win.WNDCLASSEX{
		CbSize:        uint32(unsafe.Sizeof(win.WNDCLASSEX{})),
		LpfnWndProc:   windows.NewCallback(v.message),
		HInstance:     win.GetModuleHandle(nil),
		HCursor:       win.LoadCursor(0, win.MAKEINTRESOURCE(win.IDC_ARROW)),
		HIcon:         win.LoadIcon(0, win.MAKEINTRESOURCE(win.IDI_APPLICATION)),
		HbrBackground: win.COLOR_WINDOW + 1,
		LpszClassName: wide("OLY.Persona.Display"),
	}
	if win.RegisterClassEx(&class) == 0 {
		return errors.New("无法注册 OLY 窗口")
	}
	screenW, screenH := win.GetSystemMetrics(win.SM_CXSCREEN), win.GetSystemMetrics(win.SM_CYSCREEN)
	width, height := min(screenW*9/10, 1360), min(screenH*9/10, 900)
	v.hwnd = win.CreateWindowEx(0, class.LpszClassName, wide(title),
		win.WS_OVERLAPPEDWINDOW|win.WS_CLIPCHILDREN,
		(screenW-width)/2, (screenH-height)/2, width, height,
		0, 0, class.HInstance, nil)
	if v.hwnd == 0 {
		return errors.New("无法创建 OLY 窗口")
	}

	cache, err := os.UserCacheDir()
	if err != nil {
		return err
	}
	v.DataPath = filepath.Join(cache, "OLY Persona", "WebView2")
	v.SetGlobalPermission(edge.CoreWebView2PermissionStateDeny)
	v.SetErrorCallback(func(err error) {
		showError(fmt.Errorf("请检查 Microsoft Edge WebView2 运行时\n%w", err))
	})
	v.NavigationCompletedCallback = v.navigationCompleted
	v.ProcessFailedCallback = func(*edge.ICoreWebView2, *edge.ICoreWebView2ProcessFailedEventArgs) {
		win.PostMessage(v.hwnd, showRecovery, 0, 0)
	}
	if !v.Embed(uintptr(v.hwnd)) {
		return errors.New("无法启动 WebView2 运行时")
	}
	defer v.GetController().Release()
	settings, err := v.GetSettings()
	if err != nil {
		return err
	}
	defer settings.Release()
	for _, disable := range []func(bool) error{
		settings.PutAreDevToolsEnabled,
		settings.PutAreDefaultContextMenusEnabled,
		settings.PutIsStatusBarEnabled,
		settings.PutAreHostObjectsAllowed,
		settings.PutIsWebMessageEnabled,
		settings.PutIsBuiltInErrorPageEnabled,
		v.PutIsPasswordAutosaveEnabled,
		v.PutIsGeneralAutofillEnabled,
	} {
		if err := disable(false); err != nil {
			return fmt.Errorf("请更新 Microsoft Edge WebView2 运行时\n%w", err)
		}
	}

	raw, err := v.GetController().GetCoreWebView2()
	if err != nil {
		return err
	}
	defer raw.Release()
	defer runtime.KeepAlive(v)
	if err := v.attachEvents(raw); err != nil {
		return err
	}
	// NavigationStarting can race speculative network requests. Intercept the
	// HTTP resource itself before Chromium sends it to another origin.
	v.WebResourceRequestedCallback = v.filterRequest
	v.AddWebResourceRequestedFilter("*", edge.COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL)

	v.ready = true
	v.SetBackgroundColour(16, 22, 34, 255)
	v.Resize()
	v.Navigate(s.home)
	win.ShowWindow(v.hwnd, win.SW_SHOWNORMAL)
	if err = v.Show(); err != nil {
		return err
	}
	var msg win.MSG
	for win.GetMessage(&msg, 0, 0, 0) > 0 {
		win.TranslateMessage(&msg)
		win.DispatchMessage(&msg)
	}
	return nil
}

func (v *winView) filterRequest(request *edge.ICoreWebView2WebResourceRequest, args *edge.ICoreWebView2WebResourceRequestedEventArgs) {
	to, err := request.GetUri()
	if err == nil && (v.allows(to) || strings.HasPrefix(to, "data:image/") ||
		strings.HasPrefix(to, "blob:"+v.home) || v.recovering && to == "about:blank") {
		return
	}
	blocked, err := v.Environment().CreateWebResourceResponse(nil, 403, "Forbidden", "Cache-Control: no-store\r\n")
	if err != nil {
		win.PostMessage(v.hwnd, win.WM_CLOSE, 0, 0)
		return
	}
	defer blocked.Release()
	if err := args.PutResponse(blocked); err != nil {
		win.PostMessage(v.hwnd, win.WM_CLOSE, 0, 0)
	}
}

func (v *winView) message(hwnd win.HWND, msg uint32, w, l uintptr) uintptr {
	switch msg {
	case win.WM_SIZE:
		if v.ready && w != 1 { // SIZE_MINIMIZED
			v.Resize()
		}
	case win.WM_MOVE:
		if v.ready {
			_ = v.NotifyParentWindowPositionChanged()
		}
	case win.WM_SETFOCUS:
		if v.ready {
			v.Focus()
		}
	case showRecovery:
		if v.ready && !v.recovering {
			v.recovering = true
			v.NavigateToString(v.recovery)
		}
		return 0
	case win.WM_DESTROY:
		v.ready = false
		v.ShuttingDown()
		if controller := v.GetController(); controller != nil {
			obj := (*comObject)(unsafe.Pointer(controller))
			obj.table[closeController].Call(uintptr(unsafe.Pointer(obj)))
		}
		win.PostQuitMessage(0)
		return 0
	}
	return win.DefWindowProc(hwnd, msg, w, l)
}
