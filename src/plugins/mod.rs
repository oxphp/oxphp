// Built-in plugins — each gated by Cargo features.
#[cfg(feature = "plugin-apm")]
pub mod ox_apm;
#[cfg(feature = "plugin-async")]
pub mod ox_async;
#[cfg(feature = "plugin-otel")]
pub mod ox_otel;
#[cfg(feature = "plugin-profiler")]
pub mod ox_profiler;
#[cfg(feature = "plugin-shared")]
pub mod ox_shared;

#[cfg(any(feature = "plugin-otel", feature = "plugin-profiler"))]
pub(crate) mod client_errors;

/// Adds the plugins the HTTP server runs, in the order it adds them. The
/// stub check's definitions dump builds the same set from here, so a plugin
/// added to the server cannot be missing from what the stub is checked
/// against.
pub fn add_serve_plugins(manager: &mut crate::plugin::PluginManager) {
    #[cfg(feature = "plugin-otel")]
    manager.add(Box::new(ox_otel::OtelPlugin::new()));
    #[cfg(feature = "plugin-apm")]
    manager.add(Box::new(ox_apm::ApmPlugin::new()));
    #[cfg(feature = "plugin-async")]
    manager.add(Box::new(ox_async::AsyncPlugin::new()));
    #[cfg(feature = "plugin-profiler")]
    manager.add(Box::new(ox_profiler::ProfilerPlugin::new()));
    #[cfg(feature = "plugin-shared")]
    manager.add(Box::new(ox_shared::SharedPlugin::default()));
    #[cfg(not(any(
        feature = "plugin-otel",
        feature = "plugin-apm",
        feature = "plugin-async",
        feature = "plugin-profiler",
        feature = "plugin-shared"
    )))]
    let _ = manager;
}
