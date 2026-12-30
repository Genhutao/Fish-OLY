// Package schema checks the public HTTP contract against the source tree.
// Parse the server instead of importing main or launching a listener.
package schema

import (
	"go/ast"
	"go/parser"
	"go/token"
	"path/filepath"
	"reflect"
	"strconv"
	"strings"
	"testing"
)

type registration struct {
	at      token.Position
	metered bool
	payload string
	queries []string
}

type source struct {
	routes        map[string]registration
	structs       map[string]*ast.StructType
	serverMethods map[string]*ast.BlockStmt
}

func readSource(t *testing.T) source {
	t.Helper()
	s := source{routes: map[string]registration{}, structs: map[string]*ast.StructType{}, serverMethods: map[string]*ast.BlockStmt{}}
	fset := token.NewFileSet()
	for _, subdir := range []string{".", "internal/commerce"} {
		files, err := filepath.Glob(filepath.Join("../..", subdir, "*.go"))
		if err != nil || len(files) == 0 {
			t.Fatalf("read %s: %v", subdir, err)
		}
		// input(handler) can refer to a package function in a later file.
		// Collect signatures before resolving routes, scoped to each package.
		var functions []*ast.FuncDecl
		signatures := map[string]*ast.FuncType{}
		for _, file := range files {
			if strings.HasSuffix(file, "_test.go") {
				continue
			}
			f, err := parser.ParseFile(fset, file, nil, parser.SkipObjectResolution)
			if err != nil {
				t.Fatal(err)
			}
			ast.Inspect(f, func(n ast.Node) bool {
				switch node := n.(type) {
				case *ast.TypeSpec:
					if st, ok := node.Type.(*ast.StructType); ok {
						name := node.Name.Name
						if f.Name.Name != "main" {
							name = f.Name.Name + "." + name
						}
						s.structs[name] = st
					}
				case *ast.FuncDecl:
					functions = append(functions, node)
					if node.Recv == nil {
						signatures[node.Name.Name] = node.Type
					} else if f.Name.Name == "main" && len(node.Recv.List) == 1 {
						if ptr, ok := node.Recv.List[0].Type.(*ast.StarExpr); ok {
							if typ, ok := ptr.X.(*ast.Ident); ok && typ.Name == "server" {
								s.serverMethods[node.Name.Name] = node.Body
							}
						}
					}
					return false
				}
				return true
			})
		}
		for _, fn := range functions {
			s.collectRoutes(t, fset, fn, signatures)
		}
	}
	return s
}

func literal(expr ast.Expr) (string, bool) {
	lit, ok := expr.(*ast.BasicLit)
	if !ok || lit.Kind != token.STRING {
		return "", false
	}
	v, err := strconv.Unquote(lit.Value)
	return v, err == nil
}

func callName(c *ast.CallExpr) string {
	switch f := c.Fun.(type) {
	case *ast.Ident:
		return f.Name
	case *ast.SelectorExpr:
		return f.Sel.Name
	}
	return ""
}

// Extract named read[T] and input decoders, including shared request handlers.
// Query fields read via URL.Query().Get and intParam need no running server.
func (r *registration) inspectRequest(t *testing.T, handler ast.Node, signatures map[string]*ast.FuncType) {
	ast.Inspect(handler, func(n ast.Node) bool {
		call, ok := n.(*ast.CallExpr)
		if !ok || len(call.Args) == 0 {
			return true
		}
		if indexed, ok := call.Fun.(*ast.IndexExpr); ok {
			if fn, ok := indexed.X.(*ast.Ident); ok && fn.Name == "read" {
				if tp, ok := indexed.Index.(*ast.Ident); ok {
					r.payload = tp.Name
				}
			}
		}
		keyIndex := -1
		switch callName(call) {
		case "input":
			var signature *ast.FuncType
			switch fn := call.Args[0].(type) {
			case *ast.FuncLit:
				signature = fn.Type
			case *ast.Ident:
				signature = signatures[fn.Name]
			}
			if signature == nil || len(signature.Params.List) != 2 {
				t.Errorf("%v: cannot resolve input handler signature", r.at)
				return false
			}
			if tp, ok := signature.Params.List[1].Type.(*ast.Ident); ok {
				r.payload = tp.Name
			} else {
				t.Errorf("%v: expected a named JSON input type", r.at)
			}
		case "intParam":
			keyIndex = 1
		case "Get":
			if getter, ok := call.Fun.(*ast.SelectorExpr); ok {
				if query, ok := getter.X.(*ast.CallExpr); ok && callName(query) == "Query" {
					keyIndex = 0
				}
			}
		}
		if keyIndex >= 0 && keyIndex < len(call.Args) {
			if key, ok := literal(call.Args[keyIndex]); ok {
				r.queries = append(r.queries, key)
			}
		}
		return true
	})
}

// Some route groups define get(path, fn) locally. Infer its prefix from
// HandleFunc("GET /v1/..." + path, ...) rather than duplicating it in tests.
func routePrefix(fn *ast.FuncLit) string {
	var prefix string
	ast.Inspect(fn.Body, func(n ast.Node) bool {
		c, ok := n.(*ast.CallExpr)
		if !ok || callName(c) != "HandleFunc" || len(c.Args) == 0 {
			return true
		}
		if exp, ok := c.Args[0].(*ast.BinaryExpr); ok && exp.Op == token.ADD {
			prefix, _ = literal(exp.X)
		}
		return true
	})
	return prefix
}

func (s source) collectRoutes(t *testing.T, fs *token.FileSet, fn *ast.FuncDecl, signatures map[string]*ast.FuncType) {
	wrappers := map[string]string{}
	ast.Inspect(fn.Body, func(n ast.Node) bool {
		if assign, ok := n.(*ast.AssignStmt); ok && len(assign.Lhs) == 1 && len(assign.Rhs) == 1 {
			name, named := assign.Lhs[0].(*ast.Ident)
			f, local := assign.Rhs[0].(*ast.FuncLit)
			if named && local {
				if prefix := routePrefix(f); prefix != "" {
					wrappers[name.Name] = prefix
				}
			}
		}
		c, ok := n.(*ast.CallExpr)
		if !ok || len(c.Args) < 2 {
			return true
		}
		name := callName(c)
		prefix, wrapper := wrappers[name]
		index := 0
		switch name {
		case "route":
			index = 1
		case "Handle", "HandleFunc", "register", "write":
		default:
			if !wrapper {
				return true
			}
		}
		suffix, known := literal(c.Args[index])
		if !known {
			if wrapper || name == "route" || name == "write" || name == "register" {
				t.Errorf("%v: expected a literal API route", fs.Position(c.Pos()))
			}
			// Internal helper functions forward pattern variables here.
			return true
		}
		pattern := prefix + suffix
		method, path, found := strings.Cut(pattern, " ")
		if !found || (path != "/healthz" && !strings.HasPrefix(path, "/v1/")) {
			return true
		}
		if method == "" || strings.Contains(path, " ") {
			t.Errorf("malformed route %q", pattern)
		}
		// Only metered model calls require both Idempotency-Key and SSE support.
		metered := false
		if name == "write" && len(c.Args) == 4 {
			kind, _ := literal(c.Args[2])
			metered = kind != ""
		} else if handler, ok := c.Args[len(c.Args)-1].(*ast.CallExpr); ok && callName(handler) == "worldHandler" && len(handler.Args) >= 2 {
			kind, _ := literal(handler.Args[1])
			metered = kind != ""
		}
		if old, ok := s.routes[pattern]; ok {
			t.Errorf("duplicate registration %s (%v and %v)", pattern, old.at, fs.Position(c.Pos()))
		}
		route := registration{at: fs.Position(c.Pos()), metered: metered}
		var handler ast.Node = c.Args[len(c.Args)-1]
		if method, ok := handler.(*ast.SelectorExpr); ok && name == "route" {
			if body := s.serverMethods[method.Sel.Name]; body != nil {
				handler = body
			}
		}
		route.inspectRequest(t, handler, signatures)
		s.routes[pattern] = route
		return true
	})
}

type field struct {
	typ      ast.Expr
	optional bool
}

func jsonKind(expr ast.Expr) string {
	switch typ := expr.(type) {
	case *ast.StarExpr:
		return jsonKind(typ.X)
	case *ast.ArrayType:
		return "array"
	case *ast.SelectorExpr:
		if typ.Sel.Name == "Time" {
			return "string"
		}
	case *ast.Ident:
		switch typ.Name {
		case "string":
			return "string"
		case "bool":
			return "boolean"
		case "int", "int32", "int64", "uint", "uint64":
			return "integer"
		case "float32", "float64":
			return "number"
		}
	}
	return "object"
}

// Go embedding is flattened by encoding/json. Hidden fields, including all
// credentials and vector representations, must stay out of the public schema.
func (s source) fields(t *testing.T, name string) map[string]field {
	result := map[string]field{}
	st := s.structs[name]
	if st == nil {
		t.Errorf("missing Go struct %s", name)
		return result
	}
	for _, f := range st.Fields.List {
		if len(f.Names) == 0 {
			if id, ok := f.Type.(*ast.Ident); ok {
				pkg := ""
				if i := strings.LastIndex(name, "."); i >= 0 {
					pkg = name[:i+1]
				}
				for key, v := range s.fields(t, pkg+id.Name) {
					result[key] = v
				}
			}
			continue
		}
		var tag string
		if f.Tag != nil {
			raw, err := strconv.Unquote(f.Tag.Value)
			if err != nil {
				t.Fatal(err)
			}
			tag = reflect.StructTag(raw).Get("json")
		}
		jsonName, opts, _ := strings.Cut(tag, ",")
		for _, n := range f.Names {
			if !n.IsExported() || jsonName == "-" {
				continue
			}
			key := jsonName
			if key == "" {
				key = n.Name
			}
			result[key] = field{f.Type, strings.Contains(opts, "omitempty")}
		}
	}
	return result
}
