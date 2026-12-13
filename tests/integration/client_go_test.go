// Run from federation/ to reuse its pinned Kubernetes client modules.
// This test never reads kubeconfig. CI points it at its disposable simulator.
package integration

import (
	"context"
	"encoding/json"
	"net/http"
	"os"
	"sync/atomic"
	"testing"
	"time"

	federation "github.com/arterialist/kube32/federation/pkg/client"
	appsv1 "k8s.io/api/apps/v1"
	autoscaling "k8s.io/api/autoscaling/v2"
	batchv1 "k8s.io/api/batch/v1"
	v1 "k8s.io/api/core/v1"
	"k8s.io/apimachinery/pkg/api/equality"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/util/diff"
	"k8s.io/apimachinery/pkg/util/intstr"
	"k8s.io/apimachinery/pkg/watch"
	applycore "k8s.io/client-go/applyconfigurations/core/v1"
	"k8s.io/client-go/discovery"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/rest"
)

type countRequests struct {
	http.RoundTripper
	calls atomic.Int32
}

func (c *countRequests) RoundTrip(r *http.Request) (*http.Response, error) {
	c.calls.Add(1)
	return c.RoundTripper.RoundTrip(r)
}

func TestAggregatedDiscovery(t *testing.T) {
	server := os.Getenv("KUBE32_TEST_API")
	if server == "" {
		t.Skip("set KUBE32_TEST_API to a disposable kube32-sim URL")
	}
	counter := &countRequests{}
	cfg := &rest.Config{Host: server, Timeout: 10 * time.Second, WrapTransport: func(rt http.RoundTripper) http.RoundTripper {
		counter.RoundTripper = rt
		return counter
	}}
	client, err := discovery.NewDiscoveryClientForConfig(cfg)
	if err != nil {
		t.Fatal(err)
	}
	groups, lists, err := client.ServerGroupsAndResources()
	if err != nil {
		t.Fatal(err)
	}
	if n := counter.calls.Load(); n != 2 {
		t.Fatalf("cold discovery took %d requests, want only /api and /apis", n)
	}
	if len(groups) < 13 || len(lists) < len(groups) {
		t.Fatalf("incomplete discovery: %d groups, %d versions", len(groups), len(lists))
	}
	// Cross-group subresources retain their own response kind and
	// inherit scope from their parent, including on a fresh RESTMapper.
	found := map[string]metav1.APIResource{}
	for _, list := range lists {
		for _, r := range list.APIResources {
			key := list.GroupVersion + "/" + r.Name
			if _, exists := found[key]; exists {
				t.Fatalf("duplicate resource %s", key)
			}
			found[key] = r
		}
	}
	for _, tc := range []struct {
		path, group, version, kind string
		namespaced                 bool
	}{
		{"v1/nodes", "", "v1", "Node", false},
		{"v1/pods/log", "", "v1", "Pod", true},
		{"v1/pods/eviction", "policy", "v1", "Eviction", true},
		{"v1/serviceaccounts/token", "authentication.k8s.io", "v1", "TokenRequest", true},
		{"apps/v1/deployments/scale", "autoscaling", "v1", "Scale", true},
		{"apps/v1/replicasets", "apps", "v1", "ReplicaSet", true},
		{"apps/v1/replicasets/scale", "autoscaling", "v1", "Scale", true},
		{"apps/v1/statefulsets", "apps", "v1", "StatefulSet", true},
		{"apps/v1/statefulsets/scale", "autoscaling", "v1", "Scale", true},
		{"apps/v1/controllerrevisions", "apps", "v1", "ControllerRevision", true},
		{"autoscaling/v2/horizontalpodautoscalers", "autoscaling", "v2", "HorizontalPodAutoscaler", true},
		{"autoscaling/v2/horizontalpodautoscalers/status", "autoscaling", "v2", "HorizontalPodAutoscaler", true},
		{"batch/v1/cronjobs", "batch", "v1", "CronJob", true},
		{"metrics.k8s.io/v1beta1/pods", "metrics.k8s.io", "v1beta1", "PodMetrics", true},
		{"kube32.io/v1/firmwarerollouts", "kube32.io", "v1", "FirmwareRollout", false},
	} {
		r := found[tc.path]
		if r.Kind != tc.kind || r.Group != tc.group || r.Version != tc.version || r.Namespaced != tc.namespaced || len(r.Verbs) == 0 {
			t.Errorf("%s: unexpected resource %+v", tc.path, r)
		}
	}
}

func typedClient(t *testing.T) *kubernetes.Clientset {
	t.Helper()
	server := os.Getenv("KUBE32_TEST_API")
	if server == "" {
		t.Skip("set KUBE32_TEST_API to a disposable kube32-sim URL")
	}
	c, err := kubernetes.NewForConfig(&rest.Config{
		Host: server, Timeout: 10 * time.Second,
		ContentConfig: rest.ContentConfig{ContentType: runtime.ContentTypeProtobuf, AcceptContentTypes: runtime.ContentTypeJSON},
	})
	if err != nil {
		t.Fatal(err)
	}
	return c
}

func placement() v1.PodTemplateSpec {
	grace, seconds, domains := int64(0), int64(3), int32(2)
	optional, links := true, false
	honor, ignore := v1.NodeInclusionPolicyHonor, v1.NodeInclusionPolicyIgnore
	peer := v1.PodAffinityTerm{
		TopologyKey: v1.LabelHostname, Namespaces: []string{"line-a", "line-b"},
		NamespaceSelector: &metav1.LabelSelector{},
		LabelSelector:     &metav1.LabelSelector{MatchLabels: map[string]string{"app": "sensor"}},
		MatchLabelKeys:    []string{"batch"}, MismatchLabelKeys: []string{"tenant"},
	}
	node := v1.NodeSelectorTerm{
		MatchExpressions: []v1.NodeSelectorRequirement{{Key: "zone", Operator: v1.NodeSelectorOpIn, Values: []string{"east", "west"}}},
		MatchFields:      []v1.NodeSelectorRequirement{{Key: "metadata.name", Operator: v1.NodeSelectorOpNotIn, Values: []string{"retired"}}},
	}
	return v1.PodTemplateSpec{
		ObjectMeta: metav1.ObjectMeta{Labels: map[string]string{"app": "sampler"}},
		Spec: v1.PodSpec{
			Containers: []v1.Container{{
				Name: "echo", Image: "wasm://embedded/echo:v1",
				Ports: []v1.ContainerPort{{Name: "http", ContainerPort: 8080}},
				StartupProbe: &v1.Probe{
					ProbeHandler:        v1.ProbeHandler{HTTPGet: &v1.HTTPGetAction{Path: "/boot", Port: intstr.FromInt32(8080)}},
					InitialDelaySeconds: 1, PeriodSeconds: 2, FailureThreshold: 10,
				},
				ReadinessProbe: &v1.Probe{
					ProbeHandler:     v1.ProbeHandler{HTTPGet: &v1.HTTPGetAction{Path: "/ready", Port: intstr.FromString("http")}},
					SuccessThreshold: 2, TimeoutSeconds: 3,
				},
				LivenessProbe: &v1.Probe{
					ProbeHandler:     v1.ProbeHandler{HTTPGet: &v1.HTTPGetAction{Path: "/live", Port: intstr.FromString("http"), Scheme: v1.URISchemeHTTP}},
					FailureThreshold: 5,
				},
				Resources: v1.ResourceRequirements{Limits: v1.ResourceList{v1.ResourceMemory: resource.MustParse("16Ki")}},
				EnvFrom: []v1.EnvFromSource{{Prefix: "CFG_", ConfigMapRef: &v1.ConfigMapEnvSource{
					LocalObjectReference: v1.LocalObjectReference{Name: "settings"}, Optional: &optional,
				}}},
				Env: []v1.EnvVar{
					{Name: "RATE", Value: "10"},
					{Name: "BOARD", ValueFrom: &v1.EnvVarSource{FieldRef: &v1.ObjectFieldSelector{FieldPath: "spec.nodeName"}}},
					{Name: "ACCESS", ValueFrom: &v1.EnvVarSource{SecretKeyRef: &v1.SecretKeySelector{
						LocalObjectReference: v1.LocalObjectReference{Name: "access"}, Key: "token", Optional: &optional,
					}}},
				},
				SecurityContext: &v1.SecurityContext{Capabilities: &v1.Capabilities{Add: []v1.Capability{"CHANNEL_IPC"}}},
			}},
			EnableServiceLinks:            &links,
			TerminationGracePeriodSeconds: &grace, SchedulerName: "default-scheduler",
			Overhead:     v1.ResourceList{v1.ResourceMemory: resource.MustParse("8Ki")},
			NodeSelector: map[string]string{"line": "a", "rack": "blue"},
			Tolerations: []v1.Toleration{
				{Key: "reserved", Operator: v1.TolerationOpEqual, Value: "bench", Effect: v1.TaintEffectNoExecute, TolerationSeconds: &seconds},
				{Key: "service", Operator: v1.TolerationOpExists, Effect: v1.TaintEffectNoSchedule},
			},
			Affinity: &v1.Affinity{
				NodeAffinity: &v1.NodeAffinity{
					RequiredDuringSchedulingIgnoredDuringExecution:  &v1.NodeSelector{NodeSelectorTerms: []v1.NodeSelectorTerm{node}},
					PreferredDuringSchedulingIgnoredDuringExecution: []v1.PreferredSchedulingTerm{{Weight: 42, Preference: node}},
				},
				PodAffinity:     &v1.PodAffinity{RequiredDuringSchedulingIgnoredDuringExecution: []v1.PodAffinityTerm{peer}},
				PodAntiAffinity: &v1.PodAntiAffinity{PreferredDuringSchedulingIgnoredDuringExecution: []v1.WeightedPodAffinityTerm{{Weight: 7, PodAffinityTerm: peer}}},
			},
			TopologySpreadConstraints: []v1.TopologySpreadConstraint{{
				MaxSkew: 1, TopologyKey: v1.LabelHostname, WhenUnsatisfiable: v1.DoNotSchedule, MinDomains: &domains,
				NodeTaintsPolicy: &honor, NodeAffinityPolicy: &ignore,
				LabelSelector:  &metav1.LabelSelector{MatchExpressions: []metav1.LabelSelectorRequirement{{Key: "app", Operator: metav1.LabelSelectorOpExists}}},
				MatchLabelKeys: []string{"batch"},
			}},
		},
	}
}

func TestPlacementOverProtobuf(t *testing.T) {
	client := typedClient(t)
	ctx := context.Background()
	opts := metav1.CreateOptions{DryRun: []string{metav1.DryRunAll}}
	meta := metav1.ObjectMeta{Name: "typed-placement"}
	tmpl := placement()
	check := func(kind string, got v1.PodTemplateSpec) {
		t.Helper()
		if !equality.Semantic.DeepEqual(tmpl.Spec, got.Spec) {
			t.Errorf("%s changed the Pod spec on the wire (-want +got)\n%s", kind, diff.Diff(tmpl.Spec, got.Spec))
		}
	}
	deployment, err := client.AppsV1().Deployments("default").Create(ctx, &appsv1.Deployment{ObjectMeta: meta,
		Spec: appsv1.DeploymentSpec{Selector: &metav1.LabelSelector{MatchLabels: tmpl.Labels}, Template: tmpl}}, opts)
	if err != nil {
		t.Fatal(err)
	}
	check("Deployment", deployment.Spec.Template)

	zero, surge := intstr.FromInt32(0), intstr.FromString("20%")
	history := int32(2)
	ds := appsv1.DaemonSetSpec{
		Selector: &metav1.LabelSelector{MatchLabels: tmpl.Labels}, Template: tmpl, MinReadySeconds: 7, RevisionHistoryLimit: &history,
		UpdateStrategy: appsv1.DaemonSetUpdateStrategy{Type: appsv1.RollingUpdateDaemonSetStrategyType,
			RollingUpdate: &appsv1.RollingUpdateDaemonSet{MaxUnavailable: &zero, MaxSurge: &surge}},
	}
	daemon, err := client.AppsV1().DaemonSets("default").Create(ctx, &appsv1.DaemonSet{ObjectMeta: meta, Spec: ds}, opts)
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(ds, daemon.Spec) {
		t.Errorf("DaemonSet spec changed on the wire (-want +got)\n%s", diff.Diff(ds, daemon.Spec))
	}

	tmpl.Spec.RestartPolicy = v1.RestartPolicyNever
	job, err := client.BatchV1().Jobs("default").Create(ctx, &batchv1.Job{ObjectMeta: meta, Spec: batchv1.JobSpec{Template: tmpl}}, opts)
	if err != nil {
		t.Fatal(err)
	}
	check("Job", job.Spec.Template)
}

func TestDaemonSetRevisionWatch(t *testing.T) {
	apps := typedClient(t).AppsV1()
	sets, revisions := apps.DaemonSets("default"), apps.ControllerRevisions("default")
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	const name = "typed-driver-history"
	opts := metav1.ListOptions{LabelSelector: "app=" + name}
	initial, err := revisions.List(ctx, opts)
	if err != nil {
		t.Fatal(err)
	}
	opts.ResourceVersion = initial.ResourceVersion
	stream, err := revisions.Watch(ctx, opts)
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Stop()
	labels := map[string]string{"app": name}
	driver, err := sets.Create(ctx, &appsv1.DaemonSet{
		ObjectMeta: metav1.ObjectMeta{Name: name},
		Spec: appsv1.DaemonSetSpec{
			Selector: &metav1.LabelSelector{MatchLabels: labels},
			Template: v1.PodTemplateSpec{ObjectMeta: metav1.ObjectMeta{Labels: labels}, Spec: v1.PodSpec{
				NodeSelector: map[string]string{"kubernetes.io/hostname": "unattached-board"},
				Containers:   []v1.Container{{Name: "probe", Image: "embedded/echo"}},
			}},
		},
	}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	defer sets.Delete(context.Background(), name, metav1.DeleteOptions{})
	if driver.Spec.RevisionHistoryLimit == nil || *driver.Spec.RevisionHistoryLimit != 10 ||
		driver.Spec.UpdateStrategy.Type != appsv1.RollingUpdateDaemonSetStrategyType {
		t.Fatalf("unexpected DaemonSet defaults: %+v", driver.Spec)
	}
	select {
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	case event := <-stream.ResultChan():
		record, ok := event.Object.(*appsv1.ControllerRevision)
		if !ok || event.Type != watch.Added || record.Revision != 1 || !metav1.IsControlledBy(record, driver) {
			t.Fatalf("unexpected revision event: %+v", event)
		}
		var patch struct {
			Spec struct{ Template map[string]any }
		}
		if err := json.Unmarshal(record.Data.Raw, &patch); err != nil || patch.Spec.Template["$patch"] != "replace" {
			t.Fatalf("expected a template replacement patch, got %s", record.Data.Raw)
		}
	}
}

func TestReplicaSetOverProtobuf(t *testing.T) {
	client := typedClient(t)
	sets, pods := client.AppsV1().ReplicaSets("default"), client.CoreV1().Pods("default")
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	const name = "typed-replicaset"
	zero := int32(0)
	labels := map[string]string{"app": name}
	spec := appsv1.ReplicaSetSpec{
		Replicas: &zero, MinReadySeconds: 5, Selector: &metav1.LabelSelector{MatchLabels: labels},
		Template: v1.PodTemplateSpec{ObjectMeta: metav1.ObjectMeta{Labels: labels}, Spec: v1.PodSpec{
			NodeSelector: map[string]string{"kubernetes.io/hostname": "unattached-board"},
			Containers:   []v1.Container{{Name: "sample", Image: "embedded/echo"}},
		}},
	}
	set, err := sets.Create(ctx, &appsv1.ReplicaSet{ObjectMeta: metav1.ObjectMeta{Name: name}, Spec: spec}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	defer sets.Delete(context.Background(), name, metav1.DeleteOptions{})
	if !equality.Semantic.DeepEqual(spec, set.Spec) {
		t.Fatal("ReplicaSet fields changed on the wire", diff.Diff(spec, set.Spec))
	}
	for {
		scale, err := sets.GetScale(ctx, name, metav1.GetOptions{})
		if err != nil {
			t.Fatal(err)
		}
		if scale.UID != set.UID || scale.Spec.Replicas != 0 || scale.Status.Selector != "app="+name {
			t.Fatalf("unexpected Scale: %+v", scale)
		}
		scale.Spec.Replicas = 1
		if _, err = sets.UpdateScale(ctx, name, scale, metav1.UpdateOptions{}); apierrors.IsConflict(err) {
			continue
		} else if err != nil {
			t.Fatal(err)
		}
		break
	}
	var child *v1.Pod
	for {
		state, err := sets.Get(ctx, name, metav1.GetOptions{})
		if err != nil {
			t.Fatal(err)
		}
		if state.Status.Replicas == 1 && state.Status.ObservedGeneration == state.Generation {
			found, err := pods.List(ctx, metav1.ListOptions{LabelSelector: "app=" + name})
			if err != nil || len(found.Items) != 1 || !metav1.IsControlledBy(&found.Items[0], set) {
				t.Fatalf("expected one controlled Pod, got %+v (%v)", found, err)
			}
			child = &found.Items[0]
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	defer pods.Delete(context.Background(), child.Name, metav1.DeleteOptions{})
	orphan := metav1.DeletePropagationOrphan
	if err := sets.Delete(ctx, name, metav1.DeleteOptions{PropagationPolicy: &orphan,
		Preconditions: &metav1.Preconditions{UID: &set.UID}}); err != nil {
		t.Fatal(err)
	}
	for {
		if _, err := sets.Get(ctx, name, metav1.GetOptions{}); apierrors.IsNotFound(err) {
			break
		} else if err != nil {
			t.Fatal(err)
		}
		time.Sleep(100 * time.Millisecond)
	}
	if kept, err := pods.Get(ctx, child.Name, metav1.GetOptions{}); err != nil ||
		kept.UID != child.UID || len(kept.OwnerReferences) != 0 || kept.DeletionTimestamp != nil {
		t.Fatalf("expected the original Pod without an owner, got %+v (%v)", kept, err)
	}
}

func TestStatefulSetOverProtobuf(t *testing.T) {
	client := typedClient(t)
	sets := client.AppsV1().StatefulSets("default")
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	const name = "typed-recorder"
	desired, partition, limit := int32(0), int32(1), int32(2)
	labels := map[string]string{"app": name}
	budget := intstr.FromString("50%")
	cls := "kube32-local"
	spec := appsv1.StatefulSetSpec{
		Replicas: &desired, Selector: &metav1.LabelSelector{MatchLabels: labels}, ServiceName: "recorders",
		Ordinals: &appsv1.StatefulSetOrdinals{Start: 7}, PodManagementPolicy: appsv1.ParallelPodManagement,
		RevisionHistoryLimit: &limit, MinReadySeconds: 1,
		PersistentVolumeClaimRetentionPolicy: &appsv1.StatefulSetPersistentVolumeClaimRetentionPolicy{
			WhenDeleted: appsv1.RetainPersistentVolumeClaimRetentionPolicyType,
			WhenScaled:  appsv1.RetainPersistentVolumeClaimRetentionPolicyType,
		},
		UpdateStrategy: appsv1.StatefulSetUpdateStrategy{Type: appsv1.RollingUpdateStatefulSetStrategyType,
			RollingUpdate: &appsv1.RollingUpdateStatefulSetStrategy{Partition: &partition, MaxUnavailable: &budget}},
		VolumeClaimTemplates: []v1.PersistentVolumeClaim{{ObjectMeta: metav1.ObjectMeta{Name: "data"},
			Spec: v1.PersistentVolumeClaimSpec{StorageClassName: &cls, AccessModes: []v1.PersistentVolumeAccessMode{v1.ReadWriteOncePod},
				Resources: v1.VolumeResourceRequirements{Requests: v1.ResourceList{v1.ResourceStorage: resource.MustParse("8Ki")}}}}},
		Template: v1.PodTemplateSpec{ObjectMeta: metav1.ObjectMeta{Labels: labels}, Spec: v1.PodSpec{
			NodeSelector: map[string]string{"kubernetes.io/hostname": "unattached-board"},
			Containers:   []v1.Container{{Name: "sample", Image: "embedded/echo", VolumeMounts: []v1.VolumeMount{{Name: "data", MountPath: "/data"}}}},
		}},
	}
	s, err := sets.Create(ctx, &appsv1.StatefulSet{ObjectMeta: metav1.ObjectMeta{Name: name}, Spec: spec}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	claims := client.CoreV1().PersistentVolumeClaims("default")
	defer claims.Delete(context.Background(), "data-"+name+"-7", metav1.DeleteOptions{})
	defer sets.Delete(context.Background(), name, metav1.DeleteOptions{})
	if !equality.Semantic.DeepEqual(spec, s.Spec) {
		t.Fatal("StatefulSet fields changed on the wire", diff.Diff(spec, s.Spec))
	}
	for {
		scale, err := sets.GetScale(ctx, name, metav1.GetOptions{})
		if err != nil {
			t.Fatal(err)
		}
		if scale.UID != s.UID || scale.Spec.Replicas != 0 || scale.Status.Selector != "app="+name {
			t.Fatalf("unexpected Scale: %+v", scale)
		}
		scale.Spec.Replicas = 1
		if _, err = sets.UpdateScale(ctx, name, scale, metav1.UpdateOptions{}); apierrors.IsConflict(err) {
			continue
		} else if err != nil {
			t.Fatal(err)
		}
		if _, err = sets.UpdateScale(ctx, name, scale, metav1.UpdateOptions{}); !apierrors.IsConflict(err) {
			t.Fatal("stale Scale accepted", err)
		}
		break
	}
	for {
		pod, err := client.CoreV1().Pods("default").Get(ctx, name+"-7", metav1.GetOptions{})
		if apierrors.IsNotFound(err) {
			time.Sleep(100 * time.Millisecond)
			continue
		}
		if err != nil {
			t.Fatal(err)
		}
		claim, err := claims.Get(ctx, "data-"+pod.Name, metav1.GetOptions{})
		if err != nil {
			t.Fatal(err)
		}
		if !metav1.IsControlledBy(pod, s) || pod.Spec.Hostname != pod.Name || pod.Spec.Subdomain != spec.ServiceName ||
			pod.Labels[appsv1.PodIndexLabel] != "7" || pod.Labels[appsv1.StatefulSetPodNameLabel] != pod.Name ||
			len(pod.Spec.Volumes) != 1 || pod.Spec.Volumes[0].PersistentVolumeClaim.ClaimName != claim.Name ||
			string(claim.UID) != pod.Annotations["kube32.io/volume-uid"] || len(claim.OwnerReferences) != 0 {
			t.Fatalf("incorrect ordinal, owner or claim: %+v %+v", pod, claim)
		}
		break
	}
}

func TestAutoscalerOverProtobuf(t *testing.T) {
	client := typedClient(t).AutoscalingV2().HorizontalPodAutoscalers("default")
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	const name = "typed-autoscaler"
	minimum, cpu, zero := int32(1), int32(70), int32(0)
	memory, tolerance := resource.MustParse("64Ki"), resource.MustParse("0.05")
	selectMin := autoscaling.MinChangePolicySelect
	spec := autoscaling.HorizontalPodAutoscalerSpec{
		ScaleTargetRef: autoscaling.CrossVersionObjectReference{Kind: "StatefulSet", APIVersion: "apps/v1", Name: "readers"},
		MinReplicas:    &minimum, MaxReplicas: 4,
		Metrics: []autoscaling.MetricSpec{
			{Type: autoscaling.ResourceMetricSourceType, Resource: &autoscaling.ResourceMetricSource{
				Name: v1.ResourceCPU, Target: autoscaling.MetricTarget{Type: autoscaling.UtilizationMetricType, AverageUtilization: &cpu}}},
			{Type: autoscaling.ResourceMetricSourceType, Resource: &autoscaling.ResourceMetricSource{
				Name: v1.ResourceMemory, Target: autoscaling.MetricTarget{Type: autoscaling.AverageValueMetricType, AverageValue: &memory}}},
		},
		Behavior: &autoscaling.HorizontalPodAutoscalerBehavior{
			ScaleUp: &autoscaling.HPAScalingRules{SelectPolicy: &selectMin, Tolerance: &tolerance,
				Policies: []autoscaling.HPAScalingPolicy{
					{Type: autoscaling.PodsScalingPolicy, Value: 2, PeriodSeconds: 30},
					{Type: autoscaling.PercentScalingPolicy, Value: 75, PeriodSeconds: 60},
				}},
			ScaleDown: &autoscaling.HPAScalingRules{StabilizationWindowSeconds: &zero},
		},
	}
	obj, err := client.Create(ctx, &autoscaling.HorizontalPodAutoscaler{
		ObjectMeta: metav1.ObjectMeta{Name: name}, Spec: spec,
	}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	defer client.Delete(context.Background(), name, metav1.DeleteOptions{})
	if !equality.Semantic.DeepEqual(spec, obj.Spec) {
		t.Fatal("autoscaling policy changed on the wire", diff.Diff(spec, obj.Spec))
	}
	stream, err := client.Watch(ctx, metav1.ListOptions{ResourceVersion: obj.ResourceVersion, FieldSelector: "metadata.name=" + name})
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Stop()
	select {
	case event := <-stream.ResultChan():
		hpa, ok := event.Object.(*autoscaling.HorizontalPodAutoscaler)
		if event.Type != watch.Modified || !ok || hpa.UID != obj.UID || hpa.Status.ObservedGeneration == nil ||
			*hpa.Status.ObservedGeneration != obj.Generation || len(hpa.Status.Conditions) != 3 ||
			hpa.Status.Conditions[0].Reason != "FailedGetScale" {
			t.Fatalf("missing target was not reported: %+v", event)
		}
	case <-ctx.Done():
		t.Fatal("timed out waiting for HPA status")
	}
}

func TestIndexedJobOverProtobuf(t *testing.T) {
	jobs := typedClient(t).BatchV1().Jobs("default")
	ctx := context.Background()
	mode, hold := batchv1.IndexedCompletion, true
	var parallel, completions, retries, failed, backoff, ttl int32 = 2, 8, 1, 0, 6, 0
	deadline := int64(120)
	tmpl := placement()
	tmpl.Spec.RestartPolicy = v1.RestartPolicyNever
	j := &batchv1.Job{ObjectMeta: metav1.ObjectMeta{Name: "typed-indexed"}, Spec: batchv1.JobSpec{
		Template: tmpl, Parallelism: &parallel, Completions: &completions, CompletionMode: &mode, Suspend: &hold,
		ActiveDeadlineSeconds: &deadline, TTLSecondsAfterFinished: &ttl, BackoffLimit: &backoff,
		BackoffLimitPerIndex: &retries, MaxFailedIndexes: &failed,
	}}
	dry := metav1.CreateOptions{DryRun: []string{metav1.DryRunAll}}
	result, err := jobs.Create(ctx, j, dry)
	if err != nil {
		t.Fatal(err)
	}
	const key = "batch.kubernetes.io/controller-uid"
	if result.UID == "" || result.Spec.Selector == nil || result.Spec.Selector.MatchLabels[key] != string(result.UID) ||
		result.Spec.Template.Labels[key] != string(result.UID) {
		t.Fatal("missing UID selector or Pod label")
	}
	want := j.DeepCopy()
	want.Spec.Selector = result.Spec.Selector
	want.Spec.Template.Labels = result.Spec.Template.Labels
	if !equality.Semantic.DeepEqual(want.Spec, result.Spec) {
		t.Errorf("Job spec changed on the wire (-want +got)\n%s", diff.Diff(want.Spec, result.Spec))
	}
	j.Spec.SuccessPolicy = &batchv1.SuccessPolicy{Rules: []batchv1.SuccessPolicyRule{{SucceededCount: &parallel}}}
	if _, err = jobs.Create(ctx, j, dry); !apierrors.IsInvalid(err) {
		t.Fatalf("unsupported completion policy accepted or wrong error: %v", err)
	}
}

func TestApplyFieldOwnership(t *testing.T) {
	maps := typedClient(t).CoreV1().ConfigMaps("default")
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	const name = "field-ownership"
	fleet := metav1.ApplyOptions{FieldManager: "fleet"}
	site := metav1.ApplyOptions{FieldManager: "warehouse"}
	wanted := applycore.ConfigMap(name, "default").WithData(map[string]string{"interval": "60", "topic": "air"})
	first, err := maps.Apply(ctx, wanted, fleet)
	if err != nil {
		t.Fatal(err)
	}
	defer maps.Delete(context.Background(), name, metav1.DeleteOptions{})
	if len(first.ManagedFields) != 1 || first.ManagedFields[0].Manager != "fleet" ||
		first.ManagedFields[0].Operation != metav1.ManagedFieldsOperationApply || first.ManagedFields[0].FieldsV1 == nil {
		t.Fatalf("missing field ownership on Apply: %+v", first.ManagedFields)
	}
	owned, err := applycore.ExtractConfigMap(first, "fleet")
	if err != nil || !equality.Semantic.DeepEqual(owned.Data, first.Data) {
		t.Fatalf("client-go could not extract the declared fields: %+v, %v", owned, err)
	}
	again, err := maps.Apply(ctx, wanted, fleet)
	if err != nil || again.ResourceVersion != first.ResourceVersion {
		t.Fatalf("identical apply caused a write: %+v, %v", again, err)
	}
	local := applycore.ConfigMap(name, "default").WithData(map[string]string{"interval": "30", "zone": "dock"})
	_, err = maps.Apply(ctx, local, site)
	if !apierrors.IsConflict(err) {
		t.Fatalf("expected a conflict: %v", err)
	}
	cause, ok := apierrors.StatusCause(err, metav1.CauseTypeFieldManagerConflict)
	if !ok || cause.Field != ".data.interval" {
		t.Fatalf("missing field-level conflict: %+v, %v", cause, err)
	}
	site.Force = true
	site.DryRun = []string{metav1.DryRunAll}
	preview, err := maps.Apply(ctx, local, site)
	if err != nil || preview.Data["interval"] != "30" || preview.Data["topic"] != "air" {
		t.Fatalf("unexpected forced preview: %+v, %v", preview, err)
	}
	actual, err := maps.Get(ctx, name, metav1.GetOptions{})
	if err != nil || !equality.Semantic.DeepEqual(actual, first) {
		t.Fatalf("failed apply or preview changed the object: %+v, %v", actual, err)
	}
	site.DryRun = nil
	taken, err := maps.Apply(ctx, local, site)
	if err != nil {
		t.Fatal(err)
	}
	owned, err = applycore.ExtractConfigMap(taken, "fleet")
	if err != nil || !equality.Semantic.DeepEqual(owned.Data, map[string]string{"topic": "air"}) {
		t.Fatalf("wrong fields after takeover: %+v, %v", owned, err)
	}
	rest, err := maps.Apply(ctx, applycore.ConfigMap(name, "default"), fleet)
	if err != nil || !equality.Semantic.DeepEqual(rest.Data, map[string]string{"interval": "30", "zone": "dock"}) {
		t.Fatalf("wrong fields after release: %+v, %v", rest, err)
	}
}

func TestFinalizerReleaseOverProtobuf(t *testing.T) {
	maps := typedClient(t).CoreV1().ConfigMaps("default")
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	const name, hold = "typed-cleanup", "sampling.example.org/archive"
	created, err := maps.Create(ctx, &v1.ConfigMap{ObjectMeta: metav1.ObjectMeta{
		Name: name, Finalizers: []string{hold},
	}}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	if len(created.Finalizers) != 1 || created.Finalizers[0] != hold {
		t.Fatalf("lost finalizers on create: %+v", created)
	}
	if err := maps.Delete(ctx, name, metav1.DeleteOptions{Preconditions: &metav1.Preconditions{UID: &created.UID}}); err != nil {
		t.Fatal(err)
	}
	current, err := maps.Get(ctx, name, metav1.GetOptions{})
	if err != nil || current.DeletionTimestamp == nil || current.UID != created.UID {
		t.Fatalf("wrong pending deletion: %+v, %v", current, err)
	}
	release := current.DeepCopy()
	release.Finalizers = nil
	if _, err := maps.Update(ctx, release, metav1.UpdateOptions{DryRun: []string{metav1.DryRunAll}}); err != nil {
		t.Fatal(err)
	}
	if _, err := maps.Update(ctx, release, metav1.UpdateOptions{}); err != nil {
		t.Fatal(err)
	}
	if _, err := maps.Get(ctx, name, metav1.GetOptions{}); !apierrors.IsNotFound(err) {
		t.Fatalf("expected a removed ConfigMap, got %v", err)
	}
	events, err := maps.Watch(ctx, metav1.ListOptions{FieldSelector: "metadata.name=" + name, ResourceVersion: created.ResourceVersion})
	if err != nil {
		t.Fatal(err)
	}
	defer events.Stop()
	for _, kind := range []watch.EventType{watch.Modified, watch.Deleted} {
		select {
		case evt := <-events.ResultChan():
			cm, ok := evt.Object.(*v1.ConfigMap)
			if !ok || evt.Type != kind || cm.UID != created.UID || cm.DeletionTimestamp == nil {
				t.Fatalf("expected %s for %s, got %v", kind, created.UID, evt)
			}
		case <-ctx.Done():
			t.Fatalf("missing %s", kind)
		}
	}
}

func TestConsistentListAndWatch(t *testing.T) {
	maps := typedClient(t).CoreV1().ConfigMaps("default")
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for _, name := range []string{"typed-first", "typed-last"} {
		item := &v1.ConfigMap{ObjectMeta: metav1.ObjectMeta{Name: name, Labels: map[string]string{"watch": "blue"}}}
		if _, err := maps.Create(ctx, item, metav1.CreateOptions{}); err != nil {
			t.Fatal(err)
		}
		defer maps.Delete(ctx, name, metav1.DeleteOptions{})
	}
	opts := metav1.ListOptions{LabelSelector: "watch=blue", Limit: 1}
	first, err := maps.List(ctx, opts)
	if err != nil || len(first.Items) != 1 || first.Items[0].Name != "typed-first" || first.Continue == "" {
		t.Fatalf("first page: %v, %v", first, err)
	}
	last, err := maps.Get(ctx, "typed-last", metav1.GetOptions{})
	if err != nil {
		t.Fatal(err)
	}
	old := last.DeepCopy()
	// client-go clears TypeMeta on the top-level object decoded by Get.
	// The nested list item carries the explicit wire kind and version.
	old.TypeMeta = metav1.TypeMeta{Kind: "ConfigMap", APIVersion: "v1"}
	last.Labels["watch"] = "green"
	moved, err := maps.Update(ctx, last, metav1.UpdateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	opts.Continue = first.Continue
	second, err := maps.List(ctx, opts)
	if err != nil || second.ResourceVersion != first.ResourceVersion || len(second.Items) != 1 || second.Continue != "" {
		t.Fatalf("second page: %v, %v", second, err)
	}
	if !equality.Semantic.DeepEqual(old, &second.Items[0]) {
		t.Fatalf("second page changed (-want +got)\n%s", diff.Diff(old, &second.Items[0]))
	}
	stream, err := maps.Watch(ctx, metav1.ListOptions{LabelSelector: opts.LabelSelector, ResourceVersion: first.ResourceVersion})
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Stop()
	check := func(kind watch.EventType, version string) {
		t.Helper()
		select {
		case event := <-stream.ResultChan():
			cm, ok := event.Object.(*v1.ConfigMap)
			if !ok || event.Type != kind || cm.Labels["watch"] != "blue" || cm.UID != old.UID || cm.ResourceVersion != version {
				t.Fatalf("want %v at %v, got %v", kind, version, event)
			}
		case <-ctx.Done():
			t.Fatalf("watch missing %v at %v", kind, version)
		}
	}
	check(watch.Deleted, moved.ResourceVersion)
	moved.Labels["watch"] = "blue"
	back, err := maps.Update(ctx, moved, metav1.UpdateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	check(watch.Added, back.ResourceVersion)
}

func TestCronJobOverProtobuf(t *testing.T) {
	schedules := typedClient(t).BatchV1().CronJobs("default")
	ctx := context.Background()
	zone, hold := "Asia/Kuala_Lumpur", true
	var success, failed, completions int32 = 0, 2, 3
	deadline := int64(0)
	mode := batchv1.IndexedCompletion
	tmpl := placement()
	tmpl.Spec.RestartPolicy = v1.RestartPolicyNever
	cron := &batchv1.CronJob{ObjectMeta: metav1.ObjectMeta{Name: "typed-cron"}, Spec: batchv1.CronJobSpec{
		Schedule: "15 8 * * MON-FRI", TimeZone: &zone, ConcurrencyPolicy: batchv1.ForbidConcurrent,
		Suspend: &hold, StartingDeadlineSeconds: &deadline, SuccessfulJobsHistoryLimit: &success,
		FailedJobsHistoryLimit: &failed, JobTemplate: batchv1.JobTemplateSpec{
			ObjectMeta: metav1.ObjectMeta{Labels: map[string]string{"site": "north"}},
			Spec:       batchv1.JobSpec{Template: tmpl, Completions: &completions, CompletionMode: &mode},
		},
	}}
	dry := metav1.CreateOptions{DryRun: []string{metav1.DryRunAll}}
	result, err := schedules.Create(ctx, cron, dry)
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(cron.Spec, result.Spec) {
		t.Errorf("CronJob spec changed on the wire (-want +got)\n%s", diff.Diff(cron.Spec, result.Spec))
	}
	zone = "Not/A_Zone"
	if _, err = schedules.Create(ctx, cron, dry); !apierrors.IsInvalid(err) {
		t.Fatalf("unknown time zone accepted or wrong error: %v", err)
	}
}

func TestLocalVolumeOverProtobuf(t *testing.T) {
	client := typedClient(t).CoreV1()
	ctx := context.Background()
	dry := metav1.CreateOptions{DryRun: []string{metav1.DryRunAll}}
	cls, mode := "kube32-sd", v1.PersistentVolumeFilesystem
	claim := &v1.PersistentVolumeClaim{ObjectMeta: metav1.ObjectMeta{Name: "typed-storage"}, Spec: v1.PersistentVolumeClaimSpec{
		StorageClassName: &cls, VolumeMode: &mode,
		AccessModes: []v1.PersistentVolumeAccessMode{v1.ReadWriteOncePod},
		Resources:   v1.VolumeResourceRequirements{Requests: v1.ResourceList{v1.ResourceStorage: resource.MustParse("96Ki")}},
	}}
	pvcs := client.PersistentVolumeClaims("default")
	created, err := pvcs.Create(ctx, claim, dry)
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(claim.Spec, created.Spec) || created.Status.Phase != v1.ClaimPending {
		t.Fatal("claim changed on the wire", diff.Diff(claim.Spec, created.Spec), created.Status)
	}
	if _, err = pvcs.Get(ctx, claim.Name, metav1.GetOptions{}); !apierrors.IsNotFound(err) {
		t.Fatal("dry-run persisted a claim", err)
	}
	cls = ""
	if _, err = pvcs.Create(ctx, claim, dry); !apierrors.IsInvalid(err) {
		t.Fatal("an explicit empty storage class silently used the default", err)
	}
	cls = "kube32-sd"
	claim.Spec.DataSource = &v1.TypedLocalObjectReference{Kind: "PersistentVolumeClaim", Name: "other"}
	if _, err = pvcs.Create(ctx, claim, dry); !apierrors.IsInvalid(err) {
		t.Fatal("unsupported data source was dropped", err)
	}

	vol := v1.Volume{Name: "log", VolumeSource: v1.VolumeSource{PersistentVolumeClaim: &v1.PersistentVolumeClaimVolumeSource{
		ClaimName: claim.Name, ReadOnly: true,
	}}}
	pod := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "typed-reader"}, Spec: v1.PodSpec{
		Volumes: []v1.Volume{vol},
		Containers: []v1.Container{{
			Name: "reader", Image: "wasm://embedded/echo",
			VolumeMounts: []v1.VolumeMount{{Name: "log", MountPath: "/data", ReadOnly: true}},
		}},
	}}
	pods := client.Pods("default")
	result, err := pods.Create(ctx, pod, dry)
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(result.Spec.Volumes, pod.Spec.Volumes) ||
		!equality.Semantic.DeepEqual(result.Spec.Containers, pod.Spec.Containers) {
		t.Fatal("volume or read-only mount lost on the wire", diff.Diff(pod.Spec, result.Spec))
	}
	pod.Spec.Containers[0].VolumeMounts[0].SubPath = "restricted"
	if _, err = pods.Create(ctx, pod, dry); !apierrors.IsInvalid(err) {
		t.Fatal("unsupported volume subpath was dropped", err)
	}
}

func TestPodStatusAndDeleteOptionsOverProtobuf(t *testing.T) {
	ctx := context.Background()
	pods := typedClient(t).CoreV1().Pods("default")
	// No worker has this selector. A late writer cannot compete with a
	// real kubelet or trigger the guest while the test posts status.
	pod, err := pods.Create(ctx, &v1.Pod{
		ObjectMeta: metav1.ObjectMeta{Name: "typed-status"},
		Spec: v1.PodSpec{
			NodeSelector: map[string]string{"example.com/test": "typed-status"},
			Containers:   []v1.Container{{Name: "reader", Image: "wasm://embedded/echo"}},
		},
	}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	zero := int64(0)
	del := metav1.DeleteOptions{GracePeriodSeconds: &zero, Preconditions: &metav1.Preconditions{UID: &pod.UID}}
	defer pods.Delete(ctx, pod.Name, del)
	start := metav1.NewTime(time.Unix(1720000000, 0))
	finish := metav1.NewTime(start.Add(23 * time.Second))
	pod.ResourceVersion = ""
	pod.Status = v1.PodStatus{
		Phase: v1.PodSucceeded, StartTime: &start, PodIP: "10.0.0.17",
		Conditions: []v1.PodCondition{{Type: v1.ContainersReady, Status: v1.ConditionFalse, Reason: "PodCompleted", LastTransitionTime: finish}},
		ContainerStatuses: []v1.ContainerStatus{{
			Name: "reader", RestartCount: 2, State: v1.ContainerState{Terminated: &v1.ContainerStateTerminated{
				ExitCode: 0, Reason: "Completed", StartedAt: start, FinishedAt: finish,
			}},
		}},
	}
	if _, err := pods.UpdateStatus(ctx, pod, metav1.UpdateOptions{}); err != nil {
		t.Fatal(err)
	}
	got, err := pods.Get(ctx, pod.Name, metav1.GetOptions{})
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(got.Status, pod.Status) {
		t.Fatal("stored Pod status changed on the wire", diff.Diff(pod.Status, got.Status))
	}
	wrong := pod.UID + "-other"
	stale := del
	stale.Preconditions = &metav1.Preconditions{UID: &wrong}
	if err := pods.Delete(ctx, pod.Name, stale); !apierrors.IsConflict(err) {
		t.Fatal("stale UID precondition", err)
	}
	preview := del
	preview.DryRun = []string{metav1.DryRunAll}
	if err := pods.Delete(ctx, pod.Name, preview); err != nil {
		t.Fatal("delete preview", err)
	}
	if _, err := pods.Get(ctx, pod.Name, metav1.GetOptions{}); err != nil {
		t.Fatal("dry run deleted a Pod", err)
	}
	if err := pods.Delete(ctx, pod.Name, del); err != nil {
		t.Fatal(err)
	}
	if _, err := pods.Get(ctx, pod.Name, metav1.GetOptions{}); !apierrors.IsNotFound(err) {
		t.Fatal("Pod survived deletion", err)
	}
}

func TestNamespaceLifecycleOverProtobuf(t *testing.T) {
	client := typedClient(t).CoreV1()
	ctx, cancel := context.WithTimeout(context.Background(), 40*time.Second)
	defer cancel()
	ns := client.Namespaces()
	const name = "go-namespace"
	maps := client.ConfigMaps(name)
	create := func() (*v1.ConfigMap, error) {
		return maps.Create(ctx, &v1.ConfigMap{ObjectMeta: metav1.ObjectMeta{Name: "fixture"}}, metav1.CreateOptions{})
	}
	if _, err := create(); !apierrors.IsNotFound(err) {
		t.Fatalf("missing namespace should return NotFound: %v", err)
	}
	hold := v1.FinalizerName("testing.kube32.io/archive")
	lab, err := ns.Create(ctx, &v1.Namespace{
		ObjectMeta: metav1.ObjectMeta{Name: name},
		Spec:       v1.NamespaceSpec{Finalizers: []v1.FinalizerName{hold}},
	}, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	if lab.UID == "" || lab.Status.Phase != v1.NamespaceActive || len(lab.Spec.Finalizers) != 2 {
		t.Fatalf("missing namespace identity or finalizers: %+v", lab)
	}
	if _, err := create(); err != nil {
		t.Fatal(err)
	}
	del := metav1.DeleteOptions{Preconditions: &metav1.Preconditions{UID: &lab.UID}, DryRun: []string{metav1.DryRunAll}}
	if err := ns.Delete(ctx, name, del); err != nil {
		t.Fatal(err)
	}
	if got, err := ns.Get(ctx, name, metav1.GetOptions{}); err != nil || got.DeletionTimestamp != nil {
		t.Fatalf("preview changed the namespace: %+v %v", got, err)
	}
	del.DryRun = nil
	if err := ns.Delete(ctx, name, del); err != nil {
		t.Fatal(err)
	}
	if _, err := create(); !apierrors.IsForbidden(err) {
		t.Fatalf("create inside terminating namespace: %v", err)
	}
	for {
		got, err := ns.Get(ctx, name, metav1.GetOptions{})
		if err != nil {
			t.Fatal(err)
		}
		if got.Status.Phase != v1.NamespaceTerminating || got.DeletionTimestamp == nil || got.UID != lab.UID {
			t.Fatalf("expected the original terminating namespace: %+v", got)
		}
		if len(got.Spec.Finalizers) == 1 && got.Spec.Finalizers[0] == hold {
			if _, err := maps.Get(ctx, "fixture", metav1.GetOptions{}); !apierrors.IsNotFound(err) {
				t.Fatalf("released namespace with live content: %v", err)
			}
			got.Spec.Finalizers = []v1.FinalizerName{}
			if _, err := ns.Finalize(ctx, got, metav1.UpdateOptions{}); err != nil {
				t.Fatal(err)
			}
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	for {
		_, err := ns.Get(ctx, name, metav1.GetOptions{})
		if apierrors.IsNotFound(err) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		time.Sleep(150 * time.Millisecond)
	}
}

// The bridge must provision non-default namespaces on a fresh control board.
// Ordinary CreatePod still reports NotFound to its caller.
func TestFederatedNamespaceProvisioning(t *testing.T) {
	c := typedClient(t)
	ctx, cancel := context.WithTimeout(t.Context(), 30*time.Second)
	defer cancel()
	bridge := federation.NewKube32Client(os.Getenv("KUBE32_TEST_API"))
	ns := "wire-federated"
	manifest := map[string]any{
		"kind": "Pod", "apiVersion": "v1",
		"metadata": map[string]any{"namespace": ns, "name": "receiver"},
		"spec": map[string]any{
			"nodeSelector": map[string]string{"kubernetes.io/hostname": "absent-board"},
			"containers":   []map[string]string{{"name": "echo", "image": "wasm://embedded/echo:v1"}},
		},
	}
	if _, err := bridge.CreatePod(ctx, ns, manifest); !apierrors.IsNotFound(err) {
		t.Fatalf("expected NotFound for missing namespace, got %v", err)
	}
	if _, err := bridge.CreateFederatedPod(ctx, ns, manifest); err != nil {
		t.Fatal(err)
	}
	defer c.CoreV1().Namespaces().Delete(ctx, ns, metav1.DeleteOptions{})
	got, err := c.CoreV1().Namespaces().Get(ctx, ns, metav1.GetOptions{})
	if err != nil || got.Labels["app.kubernetes.io/managed-by"] != "kube32-federation" {
		t.Fatalf("namespace %v, error %v", got, err)
	}
	pod, err := c.CoreV1().Pods(ns).Get(ctx, "receiver", metav1.GetOptions{})
	if err != nil || pod.Namespace != ns || pod.UID == "" {
		t.Fatalf("forwarded pod %v, error %v", pod, err)
	}
}

func TestResourceQuotaOverProtobuf(t *testing.T) {
	c := typedClient(t)
	ctx, cancel := context.WithTimeout(t.Context(), 25*time.Second)
	defer cancel()
	const ns = "wire-quota"
	if _, err := c.CoreV1().Namespaces().Create(ctx, &v1.Namespace{ObjectMeta: metav1.ObjectMeta{Name: ns}}, metav1.CreateOptions{}); err != nil {
		t.Fatal(err)
	}
	defer c.CoreV1().Namespaces().Delete(ctx, ns, metav1.DeleteOptions{})
	quotas := c.CoreV1().ResourceQuotas(ns)
	quota := &v1.ResourceQuota{ObjectMeta: metav1.ObjectMeta{Name: "io"}, Spec: v1.ResourceQuotaSpec{
		Hard: v1.ResourceList{
			"requests.esp32.io/gpio":  resource.MustParse("1"),
			v1.ResourceRequestsMemory: resource.MustParse("256Ki"),
			v1.ResourcePods:           resource.MustParse("2"),
			"count/jobs.batch":        resource.MustParse("3"),
		},
	}}
	// Unsupported scope filters must survive wire decoding long enough for
	// admission to reject them. Silently dropping one broadens the policy.
	scoped := quota.DeepCopy()
	scoped.Spec.Scopes = []v1.ResourceQuotaScope{v1.ResourceQuotaScopeBestEffort}
	if _, err := quotas.Create(ctx, scoped, metav1.CreateOptions{}); !apierrors.IsInvalid(err) {
		t.Fatalf("expected Invalid for scoped quota: %v", err)
	}
	scoped.Spec.Scopes = nil
	scoped.Spec.ScopeSelector = &v1.ScopeSelector{MatchExpressions: []v1.ScopedResourceSelectorRequirement{{
		ScopeName: v1.ResourceQuotaScopeNotTerminating, Operator: v1.ScopeSelectorOpExists,
	}}}
	if _, err := quotas.Create(ctx, scoped, metav1.CreateOptions{}); !apierrors.IsInvalid(err) {
		t.Fatalf("expected Invalid for quota scopeSelector: %v", err)
	}
	q, err := quotas.Create(ctx, quota, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(quota.Spec.Hard, q.Status.Hard) {
		t.Fatal("quota hard limits changed on the wire", diff.Diff(quota.Spec.Hard, q.Status.Hard))
	}
	w, err := quotas.Watch(ctx, metav1.ListOptions{ResourceVersion: q.ResourceVersion})
	if err != nil {
		t.Fatal(err)
	}
	defer w.Stop()
	create := func(name, pin string) error {
		_, err := c.CoreV1().Pods(ns).Create(ctx, &v1.Pod{
			ObjectMeta: metav1.ObjectMeta{Name: name},
			Spec: v1.PodSpec{
				NodeSelector: map[string]string{"kubernetes.io/hostname": "offline"},
				Containers: []v1.Container{{
					Name: "echo", Image: "wasm://embedded/echo:v1",
					Resources: v1.ResourceRequirements{Limits: v1.ResourceList{
						v1.ResourceMemory:    resource.MustParse("16Ki"),
						v1.ResourceName(pin): resource.MustParse("1"),
					}},
				}},
			},
		}, metav1.CreateOptions{})
		return err
	}
	if err := create("first", "esp32.io/gpio-5"); err != nil {
		t.Fatal(err)
	}
	if err := create("second", "esp.io/gpio"); !apierrors.IsForbidden(err) {
		t.Fatalf("expected Forbidden, got %v", err)
	}
	select {
	case ev := <-w.ResultChan():
		updated, ok := ev.Object.(*v1.ResourceQuota)
		if ev.Type != watch.Modified || !ok || updated.UID != q.UID {
			t.Fatalf("expected quota status update, got %+v", ev)
		}
		for _, key := range []v1.ResourceName{v1.ResourcePods, "requests.esp32.io/gpio"} {
			n := updated.Status.Used[key]
			if n.Value() != 1 {
				t.Fatalf("unexpected %s usage: %v", key, updated.Status.Used)
			}
		}
		mem := updated.Status.Used[v1.ResourceRequestsMemory]
		if mem.Value() <= 16*1024 {
			t.Fatalf("Pod overhead missing from quota: %s", mem.String())
		}
		if _, err := quotas.Update(ctx, q, metav1.UpdateOptions{}); !apierrors.IsConflict(err) {
			t.Fatalf("expected stale update to conflict: %v", err)
		}
		updated.Spec.Hard["requests.esp32.io/gpio"] = resource.MustParse("2")
		if _, err := quotas.Update(ctx, updated, metav1.UpdateOptions{}); err != nil {
			t.Fatal(err)
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	if err := create("second", "esp.io/gpio"); err != nil {
		t.Fatal(err)
	}
}

func TestLimitRangeOverProtobuf(t *testing.T) {
	c := typedClient(t)
	ctx, cancel := context.WithTimeout(t.Context(), 20*time.Second)
	defer cancel()
	const ns = "wire-limits"
	if _, err := c.CoreV1().Namespaces().Create(ctx, &v1.Namespace{ObjectMeta: metav1.ObjectMeta{Name: ns}}, metav1.CreateOptions{}); err != nil {
		t.Fatal(err)
	}
	defer c.CoreV1().Namespaces().Delete(ctx, ns, metav1.DeleteOptions{})
	mem := func(value string) v1.ResourceList {
		return v1.ResourceList{v1.ResourceMemory: resource.MustParse(value)}
	}
	limits := c.CoreV1().LimitRanges(ns)
	want := &v1.LimitRange{ObjectMeta: metav1.ObjectMeta{Name: "tiny"}, Spec: v1.LimitRangeSpec{Limits: []v1.LimitRangeItem{
		{Type: v1.LimitTypeContainer, Min: mem("8Ki"), Max: mem("64Ki"), Default: mem("48Ki"),
			DefaultRequest: mem("32Ki"), MaxLimitRequestRatio: mem("1.5")},
		{Type: v1.LimitTypePod, Max: mem("80Ki")},
		{Type: v1.LimitTypePersistentVolumeClaim, Max: v1.ResourceList{v1.ResourceStorage: resource.MustParse("64Ki")}},
	}}}
	want.Spec.Limits[0].Default[v1.ResourceCPU] = resource.MustParse("500m")
	want.Spec.Limits[0].DefaultRequest[v1.ResourceCPU] = resource.MustParse("125m")
	want.Spec.Limits[0].MaxLimitRequestRatio[v1.ResourceCPU] = resource.MustParse("4")
	got, err := limits.Create(ctx, want, metav1.CreateOptions{})
	if err != nil {
		t.Fatal(err)
	}
	if !equality.Semantic.DeepEqual(want.Spec, got.Spec) {
		t.Fatalf("limit policy changed on the wire: %s", diff.Diff(want.Spec, got.Spec))
	}
	pods := c.CoreV1().Pods(ns)
	request := &v1.Pod{ObjectMeta: metav1.ObjectMeta{Name: "sensor"}, Spec: v1.PodSpec{
		Containers:   []v1.Container{{Name: "probe", Image: "wasm://embedded/echo:v1"}},
		NodeSelector: map[string]string{"kubernetes.io/hostname": "offline"},
	}}
	preview, err := pods.Create(ctx, request, metav1.CreateOptions{DryRun: []string{metav1.DryRunAll}})
	if err != nil {
		t.Fatal(err)
	}
	r := preview.Spec.Containers[0].Resources
	if !equality.Semantic.DeepEqual(r.Requests, want.Spec.Limits[0].DefaultRequest) ||
		!equality.Semantic.DeepEqual(r.Limits, want.Spec.Limits[0].Default) {
		t.Fatalf("incorrect Pod defaults: %#v", r)
	}
	if _, err := pods.Get(ctx, request.Name, metav1.GetOptions{}); !apierrors.IsNotFound(err) {
		t.Fatalf("dry-run must not create a Pod: %v", err)
	}
	request.Spec.Containers[0].Resources.Requests = mem("32767")
	if _, err := pods.Create(ctx, request, metav1.CreateOptions{}); !apierrors.IsForbidden(err) {
		t.Fatalf("expected Forbidden above maxLimitRequestRatio: %v", err)
	}
	got.Spec.Limits[0].MaxLimitRequestRatio = mem("2")
	updated, err := limits.Update(ctx, got, metav1.UpdateOptions{})
	if err != nil || updated.ResourceVersion == got.ResourceVersion {
		t.Fatalf("failed to increase allowed ratio: %v", err)
	}
	if _, err := limits.Update(ctx, got, metav1.UpdateOptions{}); !apierrors.IsConflict(err) {
		t.Fatalf("stale policy update: %v", err)
	}
	if _, err := pods.Create(ctx, request, metav1.CreateOptions{}); err != nil {
		t.Fatal(err)
	}
}
