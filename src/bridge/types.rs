/// PHP value type (stable across PHP versions, mapped from IS_* constants).
#[repr(u8)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ValType {
    Null = 0,
    False = 1,
    True = 2,
    Long = 3,
    Double = 4,
    String = 5,
    Array = 6,
    Object = 7,
    Resource = 8,
}

impl ValType {
    pub fn from_u8(v: u8) -> Self {
        match v {
            1 => ValType::False,
            2 => ValType::True,
            3 => ValType::Long,
            4 => ValType::Double,
            5 => ValType::String,
            6 => ValType::Array,
            7 => ValType::Object,
            8 => ValType::Resource,
            _ => ValType::Null,
        }
    }

    pub fn is_bool(self) -> bool {
        matches!(self, ValType::True | ValType::False)
    }
}

/// A type a plugin function takes for an argument, as its `TypeError` names
/// it. The values are the bridge's codes for `oxphp_throw_arg_type_error`.
#[repr(u32)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ArgType {
    String = 0,
    StringOrNull = 1,
    Int = 2,
    IntOrNull = 3,
    Array = 4,
    ArrayOrNull = 5,
}

impl ArgType {
    /// Whether a value of type `actual` is taken as it is. Nothing is
    /// converted, whether or not the caller declares `strict_types`: an int is
    /// not a string here, nor a numeric string an int.
    pub fn accepts(self, actual: ValType) -> bool {
        match self {
            ArgType::String => actual == ValType::String,
            ArgType::StringOrNull => matches!(actual, ValType::String | ValType::Null),
            ArgType::Int => actual == ValType::Long,
            ArgType::IntOrNull => matches!(actual, ValType::Long | ValType::Null),
            ArgType::Array => actual == ValType::Array,
            ArgType::ArrayOrNull => matches!(actual, ValType::Array | ValType::Null),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_val_type_from_u8() {
        assert_eq!(ValType::from_u8(0), ValType::Null);
        assert_eq!(ValType::from_u8(1), ValType::False);
        assert_eq!(ValType::from_u8(2), ValType::True);
        assert_eq!(ValType::from_u8(3), ValType::Long);
        assert_eq!(ValType::from_u8(4), ValType::Double);
        assert_eq!(ValType::from_u8(5), ValType::String);
        assert_eq!(ValType::from_u8(6), ValType::Array);
        assert_eq!(ValType::from_u8(7), ValType::Object);
        assert_eq!(ValType::from_u8(8), ValType::Resource);
        assert_eq!(ValType::from_u8(255), ValType::Null);
    }

    /// Nothing is converted: only the type itself, and null where the type
    /// allows it, is taken.
    #[test]
    fn an_argument_type_takes_its_own_values_only() {
        let all = [
            ValType::Null,
            ValType::False,
            ValType::True,
            ValType::Long,
            ValType::Double,
            ValType::String,
            ValType::Array,
            ValType::Object,
            ValType::Resource,
        ];
        for (expected, own) in [
            (ArgType::String, ValType::String),
            (ArgType::Int, ValType::Long),
            (ArgType::Array, ValType::Array),
        ] {
            let or_null = match expected {
                ArgType::String => ArgType::StringOrNull,
                ArgType::Int => ArgType::IntOrNull,
                _ => ArgType::ArrayOrNull,
            };
            for actual in all {
                assert_eq!(
                    expected.accepts(actual),
                    actual == own,
                    "{expected:?} {actual:?}"
                );
                assert_eq!(
                    or_null.accepts(actual),
                    actual == own || actual == ValType::Null,
                    "{or_null:?} {actual:?}"
                );
            }
        }
    }

    #[test]
    fn test_val_type_is_bool() {
        assert!(ValType::True.is_bool());
        assert!(ValType::False.is_bool());
        assert!(!ValType::Long.is_bool());
        assert!(!ValType::Null.is_bool());
    }
}
