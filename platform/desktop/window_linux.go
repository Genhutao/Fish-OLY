package main

import (
	"errors"
	"fmt"
	"os"

	"github.com/ebitengine/purego"
)

func showError(err error) {
	fmt.Fprintln(os.Stderr, title, err)
}

// These are the C ABI signatures used by the GTK 3 / WebKitGTK 4.1 shell.
// Resolve them at startup so the Linux binary can also be built on Windows.
type gtkAPI struct {
	init           func(uintptr, uintptr) int32
	main           func()
	quit           func()
	appName        func(string)
	window         func(int32) uintptr
	title          func(uintptr, string)
	windowSize     func(uintptr, int32, int32)
	minimumSize    func(uintptr, int32, int32)
	center         func(uintptr, int32)
	add            func(uintptr, uintptr)
	show           func(uintptr)
	connect        func(uintptr, string, uintptr, uintptr, uintptr, int32) uintptr
	unref          func(uintptr)
	privateContext func() uintptr
	webview        func(uintptr) uintptr
	load           func(uintptr, string)
	loadError      func(uintptr, string, string, uintptr)
	ignore         func(uintptr)
	action         func(uintptr) uintptr
	gesture        func(uintptr) int32
	openExternal   func(string, uintptr, uintptr) int32
	request        func(uintptr) uintptr
	requestURI     func(uintptr) string
	isMain         func(uintptr) int32
	response       func(uintptr) uintptr
	responseURI    func(uintptr) string
	status         func(uintptr) uint32
	deny           func(uintptr)
	networkDomain  func() uint32
	policyDomain   func() uint32
}

func loadGTK() (*gtkAPI, error) {
	lib, err := purego.Dlopen("libwebkit2gtk-4.1.so.0", purego.RTLD_NOW|purego.RTLD_GLOBAL)
	if err != nil {
		return nil, fmt.Errorf("需要 GTK 3 和 WebKitGTK 4.1（Debian/Ubuntu 安装 libwebkit2gtk-4.1-0）\n%w", err)
	}
	api := new(gtkAPI)
	bind := func(out any, name string) {
		if err != nil {
			return
		}
		var sym uintptr
		sym, err = purego.Dlsym(lib, name)
		if err == nil {
			purego.RegisterFunc(out, sym)
		}
	}
	bind(&api.init, "gtk_init_check")
	bind(&api.main, "gtk_main")
	bind(&api.quit, "gtk_main_quit")
	bind(&api.appName, "g_set_application_name")
	bind(&api.window, "gtk_window_new")
	bind(&api.title, "gtk_window_set_title")
	bind(&api.windowSize, "gtk_window_set_default_size")
	bind(&api.minimumSize, "gtk_widget_set_size_request")
	bind(&api.center, "gtk_window_set_position")
	bind(&api.add, "gtk_container_add")
	bind(&api.show, "gtk_widget_show_all")
	bind(&api.connect, "g_signal_connect_data")
	bind(&api.unref, "g_object_unref")
	bind(&api.privateContext, "webkit_web_context_new_ephemeral")
	bind(&api.webview, "webkit_web_view_new_with_context")
	bind(&api.load, "webkit_web_view_load_uri")
	bind(&api.loadError, "webkit_web_view_load_alternate_html")
	bind(&api.ignore, "webkit_policy_decision_ignore")
	bind(&api.action, "webkit_navigation_policy_decision_get_navigation_action")
	bind(&api.gesture, "webkit_navigation_action_is_user_gesture")
	bind(&api.openExternal, "g_app_info_launch_default_for_uri")
	bind(&api.request, "webkit_navigation_action_get_request")
	bind(&api.requestURI, "webkit_uri_request_get_uri")
	bind(&api.isMain, "webkit_response_policy_decision_is_main_frame_main_resource")
	bind(&api.response, "webkit_response_policy_decision_get_response")
	bind(&api.responseURI, "webkit_uri_response_get_uri")
	bind(&api.status, "webkit_uri_response_get_status_code")
	bind(&api.deny, "webkit_permission_request_deny")
	bind(&api.networkDomain, "webkit_network_error_quark")
	bind(&api.policyDomain, "webkit_policy_error_quark")
	if err != nil {
		return nil, fmt.Errorf("WebKitGTK 接口版本不兼容，请更新系统组件\n%w", err)
	}
	return api, nil
}

func runWindow(s site) error {
	gtk, err := loadGTK()
	if err != nil {
		return err
	}
	gtk.appName(title)
	if gtk.init(0, 0) == 0 {
		return errors.New("未找到桌面显示器，请在图形会话中打开客户端")
	}
	window := gtk.window(0)
	gtk.title(window, title)
	gtk.windowSize(window, 1220, 800)
	gtk.minimumSize(window, 360, 460)
	gtk.center(window, 1)

	ctx := gtk.privateContext()
	view := gtk.webview(ctx)
	gtk.unref(ctx)
	gtk.add(window, view)
	on := func(object uintptr, name string, callback any) {
		gtk.connect(object, name, purego.NewCallback(callback), 0, 0, 0)
	}
	on(window, "destroy", func(_, _ uintptr) { gtk.quit() })
	on(view, "permission-request", func(_, request, _ uintptr) uintptr {
		gtk.deny(request)
		return 1
	})

	// Never replace an existing session on a blocked external link. A failed
	// initial redirect, on the other hand, needs a way back to the trusted site.
	loaded, recovering := false, false
	recoverPage := func() {
		if recovering {
			return
		}
		recovering = true
		gtk.loadError(view, s.recovery, "about:blank", 0)
	}
	on(view, "decide-policy", func(_, decision, kind, _ uintptr) uintptr {
		const (
			navigation = 0
			newWindow  = 1
			response   = 2
		)
		switch kind {
		case navigation:
			to := gtk.requestURI(gtk.request(gtk.action(decision)))
			if s.allows(to) {
				recovering = false
				return 0
			}
			if recovering && to == "about:blank" {
				return 0
			}
			gtk.ignore(decision)
			if !loaded {
				recoverPage()
			}
		case newWindow:
			action := gtk.action(decision)
			to := gtk.requestURI(gtk.request(action))
			if gtk.gesture(action) != 0 && s.externalLink(to) {
				gtk.openExternal(to, 0, 0)
			}
			gtk.ignore(decision)
		case response:
			if gtk.isMain(decision) == 0 {
				return 0
			}
			reply := gtk.response(decision)
			to := gtk.responseURI(reply)
			if recovering && to == "about:blank" {
				return 0
			}
			if s.allows(to) && gtk.status(reply) < 400 {
				loaded = true
				return 0
			}
			gtk.ignore(decision)
			recoverPage()
		default:
			return 0
		}
		return 1
	})
	type gError struct {
		domain  uint32
		code    int32
		message uintptr
	}
	on(view, "load-failed", func(_, _, _ uintptr, failure *gError, _ uintptr) uintptr {
		// Downloads, blocked links and superseded loads are intentional.
		// Keep the loaded account or conversation alive in these cases.
		if loaded && failure != nil &&
			(failure.domain == gtk.networkDomain() && failure.code == 302 ||
				failure.domain == gtk.policyDomain() && failure.code == 102) {
			return 1
		}
		recoverPage()
		return 1
	})
	on(view, "web-process-terminated", func(_, _, _ uintptr) {
		recoverPage()
	})
	gtk.show(window)
	gtk.load(view, s.home)
	gtk.main()
	return nil
}
