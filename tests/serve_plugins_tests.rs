//! The serve path and the stub check's definitions dump build their plugin
//! set through `add_serve_plugins`; this pins that the set still registers
//! each plugin's PHP surface.

#[test]
fn serve_plugins_register_every_plugins_php_surface() {
    let mut manager = oxphp::plugin::PluginManager::new();
    oxphp::plugins::add_serve_plugins(&mut manager);
    manager
        .init_all(&mut oxphp::events::EventDispatcher::new())
        .unwrap();
    let defs = manager.take_php_definitions();
    let fns: Vec<&str> = defs.functions.iter().map(|f| f.fqn.as_str()).collect();
    let classes: Vec<&str> = defs.classes.iter().map(|c| c.fqn.as_str()).collect();
    #[cfg(feature = "plugin-apm")]
    assert!(fns.contains(&"oxphp_apm_trace"), "{fns:?}");
    #[cfg(feature = "plugin-async")]
    assert!(fns.contains(&"oxphp_async"), "{fns:?}");
    #[cfg(feature = "plugin-profiler")]
    assert!(fns.contains(&"OxPHP\\Profile\\start"), "{fns:?}");
    #[cfg(feature = "plugin-shared")]
    assert!(classes.contains(&"OxPHP\\Shared\\Counter"), "{classes:?}");
    let _ = (&fns, &classes);
}
