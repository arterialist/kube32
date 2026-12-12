package client

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"slices"
	"sync"
	"testing"

	v1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
)

func TestForwardedNamespaceAdmission(t *testing.T) {
	const pods = "/api/v1/namespaces/lab/pods"
	const spaces = "/api/v1/namespaces"
	failure := func(code int32, reason metav1.StatusReason, kind, name string) metav1.Status {
		return metav1.Status{TypeMeta: metav1.TypeMeta{Kind: "Status", APIVersion: "v1"},
			Status: metav1.StatusFailure, Reason: reason, Code: code,
			Details: &metav1.StatusDetails{Kind: kind, Name: name}}
	}
	missing := failure(404, metav1.StatusReasonNotFound, "namespaces", "lab")
	exists := failure(409, metav1.StatusReasonAlreadyExists, "namespaces", "lab")
	for _, tc := range []struct {
		name     string
		failures []metav1.Status
		want     []string
		ok       bool
	}{
		{"present", nil, []string{pods}, true},
		{"missing", []metav1.Status{missing}, []string{pods, spaces, pods}, true},
		{"concurrent", []metav1.Status{missing, exists}, []string{pods, spaces, pods}, true},
		{"disappeared", []metav1.Status{missing, exists, missing}, []string{pods, spaces, pods}, false},
		{"terminating", []metav1.Status{failure(403, metav1.StatusReasonForbidden, "namespaces", "lab")}, []string{pods}, false},
		{"wrong namespace", []metav1.Status{failure(404, metav1.StatusReasonNotFound, "namespaces", "elsewhere")}, []string{pods}, false},
		{"other resource", []metav1.Status{failure(404, metav1.StatusReasonNotFound, "pods", "lab")}, []string{pods}, false},
		{"refused", []metav1.Status{missing, failure(403, metav1.StatusReasonForbidden, "namespaces", "lab")}, []string{pods, spaces}, false},
		{"other conflict", []metav1.Status{missing, failure(409, metav1.StatusReasonConflict, "namespaces", "lab")}, []string{pods, spaces}, false},
	} {
		t.Run(tc.name, func(t *testing.T) {
			var mu sync.Mutex
			var requests []string
			srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				mu.Lock()
				defer mu.Unlock()
				if r.Method != http.MethodPost {
					t.Errorf("method %s", r.Method)
				}
				if r.URL.Path == spaces {
					var ns v1.Namespace
					if err := json.NewDecoder(r.Body).Decode(&ns); err != nil || ns.Name != "lab" || ns.Kind != "Namespace" ||
						ns.Labels["app.kubernetes.io/managed-by"] != "kube32-federation" {
						t.Errorf("namespace payload %v, err %v", ns, err)
					}
				}
				i := len(requests)
				requests = append(requests, r.URL.Path)
				if i < len(tc.failures) {
					f := tc.failures[i]
					w.WriteHeader(int(f.Code))
					json.NewEncoder(w).Encode(f)
					return
				}
				w.WriteHeader(http.StatusCreated)
				json.NewEncoder(w).Encode(map[string]any{"metadata": map[string]string{"name": "lab"}})
			}))
			defer srv.Close()
			_, err := NewKube32Client(srv.URL).CreateFederatedPod(t.Context(), "lab", map[string]interface{}{"kind": "Pod"})
			mu.Lock()
			defer mu.Unlock()
			if (err == nil) != tc.ok || !slices.Equal(requests, tc.want) {
				t.Fatalf("requests %v, want %v, err %v, want success %v", requests, tc.want, err, tc.ok)
			}
		})
	}
}
