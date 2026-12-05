use super::ManifestSessionState;
use super::SessionManifest;

pub(crate) fn render_summary(manifest: &SessionManifest, complete_marker: bool) -> String {
    let mut text = String::new();
    push_line(&mut text, "YumeDisk Diagnostic Recorder session summary");
    push_value(&mut text, "session_id", &manifest.session_id);
    push_value(
        &mut text,
        "session_generation",
        &manifest.session_generation.to_string(),
    );
    push_value(&mut text, "component", &manifest.component);
    push_value(
        &mut text,
        "manifest_state",
        match manifest.state {
            ManifestSessionState::Recording => "recording",
            ManifestSessionState::Complete => "complete",
        },
    );
    push_value(
        &mut text,
        "complete_marker",
        if complete_marker { "true" } else { "false" },
    );
    push_value(
        &mut text,
        "event_files",
        &manifest.event_files.len().to_string(),
    );
    push_value(&mut text, "dictionary_file", &manifest.dictionary_file);
    push_value(
        &mut text,
        "window_duration_millis",
        &manifest.window_duration_millis.to_string(),
    );

    if let Some(statistics) = &manifest.statistics {
        push_value(
            &mut text,
            "events_written",
            &statistics.events_written.to_string(),
        );
        push_value(
            &mut text,
            "event_chunks_written",
            &statistics.event_chunks_written.to_string(),
        );
        push_value(
            &mut text,
            "event_bytes_written",
            &statistics.event_bytes_written.to_string(),
        );
        push_value(
            &mut text,
            "dictionary_records_written",
            &statistics.dictionary_records_written.to_string(),
        );
        push_value(
            &mut text,
            "dictionary_bytes_written",
            &statistics.dictionary_bytes_written.to_string(),
        );
        push_value(
            &mut text,
            "event_capacity_reached",
            bool_text(statistics.event_capacity_reached),
        );
        push_value(
            &mut text,
            "incident_capacity_reached",
            bool_text(statistics.incident_capacity_reached),
        );
        push_value(
            &mut text,
            "dictionary_capacity_reached",
            bool_text(statistics.dictionary_capacity_reached),
        );
        push_value(
            &mut text,
            "observed_events",
            &statistics.observed_events.to_string(),
        );
        push_value(
            &mut text,
            "observed_event_bytes",
            &statistics.observed_event_bytes.to_string(),
        );
        push_value(
            &mut text,
            "event_rate_per_second",
            &statistics.event_rate_per_second.to_string(),
        );
        push_value(
            &mut text,
            "byte_rate_per_second",
            &statistics.byte_rate_per_second.to_string(),
        );
        push_value(
            &mut text,
            "retained_window_ticks",
            &statistics.retained_window_ticks.to_string(),
        );
        push_value(
            &mut text,
            "snapshot_skipped",
            &statistics.snapshot_skipped.to_string(),
        );
        push_value(
            &mut text,
            "snapshot_completed",
            &statistics.snapshot_completed.to_string(),
        );
        push_value(
            &mut text,
            "snapshot_failed",
            &statistics.snapshot_failed.to_string(),
        );
        push_value(
            &mut text,
            "provider_event_counts",
            &format_map(&statistics.provider_event_counts),
        );
        push_value(
            &mut text,
            "provider_event_bytes",
            &format_map(&statistics.provider_event_bytes),
        );
        let recorder = &statistics.recorder;
        push_value(
            &mut text,
            "normal_enqueued",
            &recorder.normal_enqueued.to_string(),
        );
        push_value(
            &mut text,
            "critical_enqueued",
            &recorder.critical_enqueued.to_string(),
        );
        push_value(
            &mut text,
            "incident_enqueued",
            &recorder.incident_enqueued.to_string(),
        );
        push_value(
            &mut text,
            "final_enqueued",
            &recorder.final_enqueued.to_string(),
        );
        push_value(
            &mut text,
            "normal_dropped_full",
            &recorder.normal_dropped_full.to_string(),
        );
        push_value(
            &mut text,
            "critical_dropped_full",
            &recorder.critical_dropped_full.to_string(),
        );
        push_value(
            &mut text,
            "incident_dropped_full",
            &recorder.incident_dropped_full.to_string(),
        );
        push_value(
            &mut text,
            "incident_dropped_capacity",
            &recorder.incident_dropped_capacity.to_string(),
        );
        push_value(
            &mut text,
            "dropped_capacity",
            &recorder.dropped_capacity.to_string(),
        );
        push_value(
            &mut text,
            "dropped_stale_generation",
            &recorder.dropped_stale_generation.to_string(),
        );
        push_value(
            &mut text,
            "dropped_closed",
            &recorder.dropped_closed.to_string(),
        );
        push_value(
            &mut text,
            "dropped_collector_failed",
            &recorder.dropped_collector_failed.to_string(),
        );
        push_value(
            &mut text,
            "dropped_invalid_schema",
            &recorder.dropped_invalid_schema.to_string(),
        );
        push_value(
            &mut text,
            "dictionary_dropped_capacity",
            &recorder.dictionary_dropped_capacity.to_string(),
        );
        push_value(
            &mut text,
            "normal_max_depth",
            &recorder.normal_max_depth.to_string(),
        );
        push_value(
            &mut text,
            "critical_max_depth",
            &recorder.critical_max_depth.to_string(),
        );
        push_value(
            &mut text,
            "incident_max_depth",
            &recorder.incident_max_depth.to_string(),
        );
        push_value(
            &mut text,
            "final_max_depth",
            &recorder.final_max_depth.to_string(),
        );
    } else {
        push_line(&mut text, "statistics=unavailable");
    }

    for provider in &manifest.providers {
        let error = provider
            .last_error
            .as_deref()
            .map(sanitize_value)
            .unwrap_or_else(|| "none".to_string());
        push_line(
            &mut text,
            &format!(
                "provider={} state={} error={}",
                provider.name, provider.state, error
            ),
        );
    }
    text
}

fn bool_text(value: bool) -> &'static str {
    if value { "true" } else { "false" }
}

fn push_value(text: &mut String, name: &str, value: &str) {
    push_line(text, &format!("{name}={value}"));
}

fn format_map(values: &std::collections::BTreeMap<u16, u64>) -> String {
    values
        .iter()
        .map(|(key, value)| format!("{key}:{value}"))
        .collect::<Vec<_>>()
        .join(",")
}

fn push_line(text: &mut String, line: &str) {
    text.push_str(line);
    text.push('\n');
}

fn sanitize_value(value: &str) -> String {
    value
        .chars()
        .map(|character| {
            if character.is_control() {
                ' '
            } else {
                character
            }
        })
        .collect()
}
