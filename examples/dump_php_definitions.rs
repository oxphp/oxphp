//! Prints the PHP functions, classes, interfaces, enums and attributes the
//! server's plugins register, as the symbol model `scripts/check-stub.sh`
//! compares `oxphp.stub.php` against. Unlike Reflection inside PHP, this
//! keeps the parameter types and class-typed returns the plugins declare:
//! the bridge does not pass those to Zend.

use std::process::ExitCode;

use oxphp::events::EventDispatcher;
use oxphp::plugin::builders::definitions::{
    PhpConstantDef, PhpDefinitions, PhpMethodDef, PhpParamDef, PhpPropertyDef,
};
use oxphp::plugin::types::{PhpType, BRIDGE_RT_NONE};
use oxphp::plugin::{MagicMethod, Modifiers, PluginManager, Visibility};
use serde_json::{json, Map, Value};

fn main() -> ExitCode {
    let mut manager = PluginManager::new();
    oxphp::plugins::add_serve_plugins(&mut manager);
    if let Err(e) = manager.init_all(&mut EventDispatcher::new()) {
        eprintln!("dump_php_definitions: plugin initialization failed: {e}");
        return ExitCode::FAILURE;
    }
    let model = model(&manager.take_php_definitions());
    println!(
        "{}",
        serde_json::to_string_pretty(&model).expect("the model holds only plain values")
    );
    ExitCode::SUCCESS
}

fn php_type(t: &PhpType) -> String {
    let join =
        |parts: &[PhpType], sep: &str| parts.iter().map(php_type).collect::<Vec<_>>().join(sep);
    match t {
        PhpType::Null => "null".into(),
        PhpType::Bool => "bool".into(),
        PhpType::Int => "int".into(),
        PhpType::Float => "float".into(),
        PhpType::String => "string".into(),
        PhpType::Array => "array".into(),
        PhpType::Object => "object".into(),
        PhpType::Mixed => "mixed".into(),
        PhpType::Void => "void".into(),
        PhpType::Iterable => "iterable".into(),
        PhpType::Callable => "callable".into(),
        PhpType::Never => "never".into(),
        PhpType::False => "false".into(),
        PhpType::True => "true".into(),
        PhpType::Self_ => "self".into(),
        PhpType::Static_ => "static".into(),
        PhpType::Parent_ => "parent".into(),
        PhpType::Class(n) | PhpType::Interface(n) | PhpType::Enum(n) => name(n),
        PhpType::Nullable(inner) => format!("?{}", php_type(inner)),
        PhpType::Union(parts) => join(parts, "|"),
        PhpType::Intersection(parts) => join(parts, "&"),
    }
}

fn name(n: &str) -> String {
    n.trim_start_matches('\\').to_string()
}

fn is_test_symbol(n: &str) -> bool {
    name(n).to_ascii_lowercase().starts_with("oxphp\\test\\")
}

fn visibility(v: Visibility) -> &'static str {
    match v {
        Visibility::Public => "public",
        Visibility::Protected => "protected",
        Visibility::Private => "private",
    }
}

fn params(ps: &[PhpParamDef]) -> Value {
    ps.iter()
        .map(|p| {
            json!({
                "name": p.name,
                "type": php_type(&p.php_type),
                "optional": !p.required,
                "variadic": p.is_variadic,
                // The bridge registers every plugin parameter by value.
                "byref": false,
                "default": p.default.as_ref().map(|d| d.to_php_literal()),
            })
        })
        .collect()
}

fn function(fqn: &str, ps: &[PhpParamDef], ret: &Option<PhpType>) -> Map<String, Value> {
    let mut f = Map::new();
    f.insert("name".into(), json!(name(fqn)));
    f.insert("params".into(), params(ps));
    f.insert("return".into(), json!(ret.as_ref().map(php_type)));
    // Where the bridge has no tag for the return type, Zend's arginfo, and so
    // Reflection, shows none: the check compares the return with the runtime
    // only where this is true.
    f.insert(
        "return_bridged".into(),
        json!(ret
            .as_ref()
            .is_none_or(|t| t.to_bridge_tag().0 != BRIDGE_RT_NONE)),
    );
    f
}

// Reflection reports every interface method abstract whatever the
// registration said, so `in_interface` forces it to match.
fn methods(ms: &[PhpMethodDef], in_interface: bool, sealed: bool) -> Value {
    let mut out = Map::new();
    for m in ms.iter().filter(|m| reachable(m.visibility, sealed)) {
        let mut f = function(&m.name, &m.params, &m.return_type);
        f.insert("visibility".into(), json!(visibility(m.visibility)));
        f.insert(
            "static".into(),
            json!(m.modifiers.contains(Modifiers::STATIC)),
        );
        f.insert(
            "abstract".into(),
            json!(in_interface || m.modifiers.contains(Modifiers::ABSTRACT)),
        );
        f.insert(
            "final".into(),
            json!(m.modifiers.contains(Modifiers::FINAL)),
        );
        out.insert(m.name.to_ascii_lowercase(), Value::Object(f));
    }
    Value::Object(out)
}

// A member no user code can reach is not API: a private one, or a protected
// one of a class nothing can extend (final, or an enum).
fn reachable(v: Visibility, sealed: bool) -> bool {
    v == Visibility::Public || (v == Visibility::Protected && !sealed)
}

// The bridge installs a magic handler as a public method only when the magic
// takes no arguments; one with arguments, such as `__get` or `__call`, is not
// installed at all. Return types follow `MagicMethod::return_tag`.
fn add_magic_methods<T>(methods: &mut Value, handlers: &[Option<T>]) {
    for (i, slot) in handlers.iter().enumerate() {
        let Some(magic) = slot.as_ref().and(MagicMethod::from_index(i)) else {
            continue;
        };
        if magic.arity() != (0, 0) {
            continue;
        }
        let ret = match magic {
            MagicMethod::ToString => Some("string"),
            MagicMethod::Clone | MagicMethod::Destruct | MagicMethod::Wakeup => Some("void"),
            MagicMethod::DebugInfo | MagicMethod::Serialize | MagicMethod::Sleep => Some("array"),
            _ => None,
        };
        let mut f = Map::new();
        f.insert("name".into(), json!(magic.php_name()));
        f.insert("params".into(), json!([]));
        f.insert("return".into(), json!(ret));
        f.insert("return_bridged".into(), json!(true));
        f.insert("visibility".into(), json!("public"));
        f.insert("static".into(), json!(false));
        f.insert("abstract".into(), json!(false));
        f.insert("final".into(), json!(false));
        methods[magic.php_name().to_ascii_lowercase()] = Value::Object(f);
    }
}

fn constants(cs: &[PhpConstantDef], sealed: bool) -> Value {
    cs.iter()
        .filter(|c| reachable(c.visibility, sealed))
        .map(|c| (c.name.clone(), json!(c.value.to_php_literal())))
        .collect::<Map<_, _>>()
        .into()
}

fn properties(ps: &[PhpPropertyDef], sealed: bool) -> Value {
    ps.iter()
        .filter(|p| reachable(p.visibility, sealed))
        .map(|p| {
            let v = json!({
                "visibility": visibility(p.visibility),
                "type": php_type(&p.php_type),
                "static": p.modifiers.contains(Modifiers::STATIC),
                "readonly": p.modifiers.contains(Modifiers::READONLY),
            });
            (p.name.clone(), v)
        })
        .collect::<Map<_, _>>()
        .into()
}

#[allow(clippy::too_many_arguments)]
fn class(
    fqn: &str,
    kind: &str,
    modifiers: Modifiers,
    parent: Option<&str>,
    interfaces: &[String],
    consts: Value,
    props: Value,
    meths: Value,
) -> Value {
    let mut ifaces: Vec<String> = interfaces.iter().map(|i| name(i)).collect();
    ifaces.sort();
    json!({
        "name": name(fqn),
        "kind": kind,
        "final": modifiers.contains(Modifiers::FINAL),
        "abstract": modifiers.contains(Modifiers::ABSTRACT),
        "readonly": modifiers.contains(Modifiers::READONLY),
        "parent": parent.map(name),
        "interfaces": ifaces,
        "constants": consts,
        "cases": Value::Null,
        "backing": Value::Null,
        "properties": props,
        "methods": meths,
    })
}

fn model(defs: &PhpDefinitions) -> Value {
    let mut functions = Map::new();
    for f in defs.functions.iter().filter(|f| !is_test_symbol(&f.fqn)) {
        functions.insert(
            name(&f.fqn).to_ascii_lowercase(),
            Value::Object(function(&f.fqn, &f.params, &f.return_type)),
        );
    }

    let mut classes = Map::new();
    let mut put = |fqn: &str, v: Value| {
        if !is_test_symbol(fqn) {
            classes.insert(name(fqn).to_ascii_lowercase(), v);
        }
    };
    for c in &defs.classes {
        let sealed = c.modifiers.contains(Modifiers::FINAL);
        let mut meths = methods(&c.methods, false, sealed);
        add_magic_methods(&mut meths, &c.magic_handlers);
        put(
            &c.fqn,
            class(
                &c.fqn,
                "class",
                c.modifiers,
                c.parent.as_deref(),
                &c.interfaces,
                constants(&c.constants, sealed),
                properties(&c.properties, sealed),
                meths,
            ),
        );
    }
    for i in &defs.interfaces {
        let parents: Vec<String> = i.parent.iter().cloned().collect();
        put(
            &i.fqn,
            class(
                &i.fqn,
                "interface",
                Modifiers::empty(),
                None,
                &parents,
                constants(&i.constants, false),
                json!({}),
                methods(&i.methods, true, false),
            ),
        );
    }
    for e in &defs.enums {
        let mut v = class(
            &e.fqn,
            "enum",
            // PHP refuses to extend any enum, and Reflection reports internal
            // ones not final: the flag says nothing about an enum.
            Modifiers::empty(),
            None,
            &e.interfaces,
            constants(&e.constants, true),
            json!({}),
            methods(&e.methods, false, true),
        );
        v["backing"] = json!(e.backing_type.as_ref().map(php_type));
        v["cases"] = e
            .cases
            .iter()
            .map(|c| {
                (
                    c.name.clone(),
                    json!(c.value.as_ref().map(|v| v.to_php_literal())),
                )
            })
            .collect::<Map<_, _>>()
            .into();
        put(&e.fqn, v);
    }
    for a in &defs.attributes {
        let mut ctor = Map::new();
        if !a.params.is_empty() {
            let mut f = function("__construct", &a.params, &None);
            f.insert("visibility".into(), json!("public"));
            f.insert("static".into(), json!(false));
            f.insert("abstract".into(), json!(false));
            f.insert("final".into(), json!(false));
            ctor.insert("__construct".into(), Value::Object(f));
        }
        put(
            &a.fqn,
            class(
                &a.fqn,
                "class",
                Modifiers::empty(),
                None,
                &[],
                json!({}),
                properties(&a.properties, false),
                Value::Object(ctor),
            ),
        );
    }

    json!({
        "source": "definitions",
        "functions": functions,
        "classes": classes,
        "constants": {},
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use oxphp::plugin::builders::definitions::{PhpClassDef, PhpEnumDef};

    #[test]
    fn php_type_spells_types_as_php_declares_them() {
        assert_eq!(
            php_type(&PhpType::Nullable(Box::new(PhpType::Class("A\\B".into())))),
            "?A\\B"
        );
        assert_eq!(
            php_type(&PhpType::Union(vec![
                PhpType::Int,
                PhpType::String,
                PhpType::Null
            ])),
            "int|string|null"
        );
        assert_eq!(
            php_type(&PhpType::Intersection(vec![
                PhpType::Interface("A".into()),
                PhpType::Interface("B".into())
            ])),
            "A&B"
        );
        assert_eq!(php_type(&PhpType::Self_), "self");
        assert_eq!(php_type(&PhpType::Static_), "static");
        assert_eq!(php_type(&PhpType::Parent_), "parent");
        assert_eq!(
            php_type(&PhpType::Enum("OxPHP\\Shared\\Ordering".into())),
            "OxPHP\\Shared\\Ordering"
        );
        assert_eq!(php_type(&PhpType::Callable), "callable");
        assert_eq!(php_type(&PhpType::Float), "float");
        assert_eq!(php_type(&PhpType::Bool), "bool");
    }

    fn property(name: &str, visibility: Visibility) -> PhpPropertyDef {
        PhpPropertyDef {
            name: name.into(),
            php_type: PhpType::Int,
            visibility,
            modifiers: Modifiers::empty(),
            default: None,
        }
    }

    #[test]
    fn model_marks_the_returns_the_bridge_passes_to_zend() {
        let bridged = |ret: Option<PhpType>| function("f", &[], &ret)["return_bridged"].clone();
        assert_eq!(bridged(None), json!(true));
        assert_eq!(bridged(Some(PhpType::Int)), json!(true));
        assert_eq!(
            bridged(Some(PhpType::Nullable(Box::new(PhpType::Bool)))),
            json!(true)
        );
        assert_eq!(bridged(Some(PhpType::Class("A\\B".into()))), json!(false));
        assert_eq!(
            bridged(Some(PhpType::Nullable(Box::new(PhpType::Class(
                "A".into()
            ))))),
            json!(false)
        );
        assert_eq!(
            bridged(Some(PhpType::Union(vec![PhpType::Int, PhpType::String]))),
            json!(false)
        );
    }

    #[test]
    fn plugin_parameters_are_passed_by_value() {
        let p = params(&[PhpParamDef::required("out", PhpType::Array)]);
        assert_eq!(p[0]["byref"], json!(false));
    }

    #[test]
    fn model_keeps_only_members_user_code_can_reach() {
        let mut sealed = PhpClassDef::new("OxPHP\\Sealed");
        sealed.modifiers = Modifiers::FINAL;
        sealed.properties = vec![
            property("open", Visibility::Public),
            property("guarded", Visibility::Protected),
            property("hidden", Visibility::Private),
        ];
        let mut base = PhpClassDef::new("OxPHP\\Base");
        base.properties = vec![
            property("guarded", Visibility::Protected),
            property("hidden", Visibility::Private),
        ];
        let defs = PhpDefinitions {
            classes: vec![sealed, base],
            enums: vec![PhpEnumDef::new("OxPHP\\Mode")],
            ..Default::default()
        };

        let m = model(&defs);
        let keys = |class: &str| -> Vec<String> {
            m["classes"][class]["properties"]
                .as_object()
                .unwrap()
                .keys()
                .cloned()
                .collect()
        };
        assert_eq!(keys("oxphp\\sealed"), ["open"]);
        assert_eq!(keys("oxphp\\base"), ["guarded"]);
        assert_eq!(m["classes"]["oxphp\\mode"]["final"], json!(false));
    }

    #[test]
    fn model_lists_the_magic_methods_the_bridge_installs() {
        let mut c = PhpClassDef::new("OxPHP\\Handle");
        for magic in [MagicMethod::Clone, MagicMethod::ToString, MagicMethod::Get] {
            c.magic_handlers[magic.index()] = Some(Box::new(|_| Ok(())));
        }
        let defs = PhpDefinitions {
            classes: vec![c],
            ..Default::default()
        };

        let m = model(&defs);
        let methods = &m["classes"]["oxphp\\handle"]["methods"];
        assert_eq!(methods["__clone"]["return"], json!("void"));
        assert_eq!(methods["__clone"]["visibility"], json!("public"));
        assert_eq!(methods["__tostring"]["name"], json!("__toString"));
        assert_eq!(methods["__tostring"]["return"], json!("string"));
        assert!(methods.get("__get").is_none(), "{methods}");
    }
}
