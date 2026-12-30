package schema

import (
	"fmt"
	"go/ast"
	"os"
	"path/filepath"
	"reflect"
	"regexp"
	"slices"
	"strings"
	"testing"

	"gopkg.in/yaml.v3"
)

type object = map[string]any

const commerceFile = "../internal/commerce/openapi.yaml"

type document struct {
	name    string
	data    object
	billing *document
}

func loadDocument(t *testing.T, name string) *document {
	t.Helper()
	path := filepath.Join("../../api", name)
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	doc := &document{name: name}
	if err = yaml.Unmarshal(raw, &doc.data); err != nil {
		t.Fatalf("%s: %v", path, err)
	}
	if doc.data["openapi"] != "3.1.0" {
		t.Errorf("%s: expected OpenAPI 3.1.0", name)
	}
	return doc
}

func asObject(v any) object { o, _ := v.(object); return o }
func asList(v any) []any    { items, _ := v.([]any); return items }

func get(node object, keys ...string) object {
	for _, k := range keys {
		node = asObject(node[k])
	}
	return node
}

// Resolve local JSON Pointers and the checked-in commerce document. Never
// follow arbitrary external URLs while running the repository tests.
func (d *document) resolve(t *testing.T, node object) (*document, object) {
	t.Helper()
	for i := 0; i < 12; i++ {
		ref, ok := node["$ref"].(string)
		if !ok {
			return d, node
		}
		name, pointer, ok := strings.Cut(ref, "#/")
		if !ok {
			t.Fatalf("bad reference in %s: %s", d.name, ref)
		}
		if name != "" {
			if name != commerceFile || d.billing == nil {
				t.Fatalf("unsupported reference %s", ref)
			}
			d = d.billing
		}
		node = d.data
		for _, key := range strings.Split(pointer, "/") {
			key = strings.NewReplacer("~1", "/", "~0", "~").Replace(key)
			node = asObject(node[key])
			if node == nil {
				t.Fatalf("unresolved reference in %s: %s", d.name, ref)
			}
		}
	}
	t.Fatalf("cyclic reference in %s", d.name)
	return nil, nil
}

func (d *document) checkReferences(t *testing.T, v any) {
	switch current := v.(type) {
	case object:
		if _, ok := current["$ref"]; ok {
			d.resolve(t, current)
		}
		for _, value := range current {
			d.checkReferences(t, value)
		}
	case []any:
		for _, item := range current {
			d.checkReferences(t, item)
		}
	}
}

func (d *document) checkType(t *testing.T, path string, expr ast.Expr, schema object) {
	owner, def := d.resolve(t, schema)
	kind := jsonKind(expr)
	if typ := def["type"]; typ != kind && !slices.Contains(asList(typ), any(kind)) {
		t.Errorf("%s is %s in Go but %v in OpenAPI", path, kind, typ)
		return
	}
	switch typ := expr.(type) {
	case *ast.ArrayType:
		owner.checkType(t, path+"[]", typ.Elt, get(def, "items"))
	case *ast.MapType:
		owner.checkType(t, path+"{}", typ.Value, get(def, "additionalProperties"))
	case *ast.StarExpr:
		owner.checkType(t, path, typ.X, def)
	case *ast.Ident:
		if target, ok := def["x-go-type"].(string); ok && target != typ.Name {
			t.Errorf("%s points to %s in Go but %s in OpenAPI", path, typ.Name, target)
		}
	case *ast.SelectorExpr:
		if typ.Sel.Name == "Time" && def["format"] != "date-time" {
			t.Errorf("%s should be an RFC 3339 date-time", path)
		}
	}
}

func checkShapes(t *testing.T, s source, d *document) {
	// The standalone commerce document intentionally has no dependency on
	// this checker. Its public structs participate in the same field checks.
	billing := map[string]string{
		"BillingSummary": "commerce.Summary", "BillingPlan": "commerce.Plan", "BillingOrder": "commerce.Order",
		"BillingUsage": "commerce.Usage", "BillingGrant": "commerce.grantRecord",
		"BillingAdminOrder": "commerce.adminOrder", "BillingReview": "commerce.reviewRecord",
		"BillingReviewInput": "commerce.reviewInput", "BillingRevokeInput": "commerce.revokeInput",
		"BillingOverview": "commerce.Overview",
	}
	for key, value := range get(d.data, "components", "schemas") {
		owner, def := d.resolve(t, asObject(value))
		name, _ := def["x-go-type"].(string)
		if name == "" {
			name = billing[key]
		}
		if name == "" {
			continue
		}
		fields := s.fields(t, name)
		props := get(def, "properties")
		required := asList(def["required"])
		for jsonKey, f := range fields {
			property := asObject(props[jsonKey])
			if property == nil {
				t.Errorf("%s.%s missing from %s", name, jsonKey, key)
				continue
			}
			owner.checkType(t, key+"."+jsonKey, f.typ, property)
			if !strings.HasSuffix(key, "Input") && f.optional == slices.Contains(required, any(jsonKey)) {
				t.Errorf("%s.%s requiredness differs from Go JSON tags", key, jsonKey)
			}
		}
		for k := range props {
			if _, ok := fields[k]; !ok {
				t.Errorf("%s.%s not serialized by Go %s", key, k, name)
			}
		}
	}
}

var placeholder = regexp.MustCompile(`\{([A-Za-z0-9_]+)\}`)

func (d *document) checkOperation(t *testing.T, pattern, path string, op object, r registration) {
	params := map[string]object{}
	for _, p := range asList(op["parameters"]) {
		_, decl := d.resolve(t, asObject(p))
		key := fmt.Sprint(decl["in"], "/", decl["name"])
		if _, ok := params[key]; ok {
			t.Errorf("%s repeats %s", pattern, key)
		}
		params[key] = decl
		if decl["in"] == "path" && !strings.Contains(path, "{"+fmt.Sprint(decl["name"])+"}") {
			t.Errorf("%s declares a path parameter missing from its template: %s", pattern, key)
		}
	}
	for _, token := range placeholder.FindAllStringSubmatch(path, -1) {
		if params["path/"+token[1]]["required"] != true {
			t.Errorf("%s missing required path parameter %s", pattern, token[1])
		}
	}
	for _, key := range r.queries {
		if params["query/"+key] == nil {
			t.Errorf("%s missing query parameter %s", pattern, key)
		}
	}
	if r.payload != "" {
		body := get(op, "requestBody")
		_, schema := d.resolve(t, get(body, "content", "application/json", "schema"))
		if body["required"] != true || schema["x-go-type"] != r.payload {
			t.Errorf("%s expects a required JSON body with x-go-type %s", pattern, r.payload)
		}
	}
	if !strings.HasPrefix(pattern, "GET ") && path != "/v1/billing/webhook" {
		client := params["header/X-OLY-Client"]
		if client["required"] != true || get(client, "schema")["const"] != "web" {
			t.Errorf("%s must declare X-OLY-Client web", pattern)
		}
	}
	content := get(op, "responses", "200", "content")
	if len(content) == 0 {
		t.Errorf("%s missing documented success body", pattern)
	}
	if r.metered || pattern == "POST /v1/billing/orders" || strings.HasPrefix(pattern, "POST /v1/admin/billing/") {
		if params["header/Idempotency-Key"]["required"] != true {
			t.Errorf("%s missing idempotency key", pattern)
		}
	}
	if r.metered || path == "/v1/stream" {
		events := get(content, "text/event-stream", "x-events")
		expected := []string{"sync", "ping", "expired"}
		if r.metered {
			expected = []string{"delta", "done", "error"}
			if !reflect.DeepEqual(events["done"], get(content, "application/json", "schema")) {
				t.Errorf("%s final SSE payload and JSON response differ", pattern)
			}
		}
		for _, evt := range expected {
			if events[evt] == nil {
				t.Errorf("%s missing SSE event %s", pattern, evt)
			}
		}
	}
}

// The Go test cache tracks files that are read here. Passing -count=1 also
// catches edits to a newly added source file on toolchains with older caches.
func TestHTTPContract(t *testing.T) {
	src := readSource(t)
	root := loadDocument(t, "openapi.yaml")
	root.billing = loadDocument(t, commerceFile)
	root.checkReferences(t, root.data)
	root.billing.checkReferences(t, root.billing.data)
	checkShapes(t, src, root)
	operations := map[string]string{}
	published := map[string]bool{}
	for path, value := range get(root.data, "paths") {
		doc, item := root.resolve(t, asObject(value))
		for method, v := range item {
			if !slices.Contains([]string{"get", "post", "put", "delete", "patch", "head", "options", "trace"}, method) {
				continue
			}
			op := asObject(v)
			pattern := strings.ToUpper(method) + " " + path
			if published[pattern] {
				t.Errorf("%s documented twice", pattern)
			}
			published[pattern] = true
			route, ok := src.routes[pattern]
			if !ok {
				t.Errorf("%s in OpenAPI has no Go registration", pattern)
			}
			id, _ := op["operationId"].(string)
			if id == "" || operations[id] != "" {
				t.Errorf("%s missing or duplicate operationId %q, previously %s", pattern, id, operations[id])
			}
			operations[id] = pattern
			doc.checkOperation(t, pattern, path, op, route)
		}
	}
	for pattern, route := range src.routes {
		if !published[pattern] {
			t.Errorf("%v: %s missing from OpenAPI", route.at, pattern)
		}
	}
	t.Logf("%d HTTP operations on %d paths, %d schema components", len(published), len(get(root.data, "paths")), len(get(root.data, "components", "schemas")))
}
