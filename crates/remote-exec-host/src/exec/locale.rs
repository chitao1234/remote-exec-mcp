use crate::config::ProcessEnvironment;

#[cfg(not(windows))]
mod posix;
#[cfg(not(windows))]
use posix::resolve;

#[cfg(windows)]
fn resolve(_environment: &ProcessEnvironment) -> LocaleEnvPlan {
    LocaleEnvPlan::from_strategy(LocaleStrategy::Direct("C.UTF-8".to_string()))
}

#[cfg_attr(windows, allow(dead_code))]
#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum LocaleStrategy {
    Direct(String),
    HybridCType(String),
    LangCOnly,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct LocaleEnvPlan {
    strategy: LocaleStrategy,
}

impl LocaleEnvPlan {
    pub(crate) fn from_strategy(strategy: LocaleStrategy) -> Self {
        Self { strategy }
    }

    pub(crate) fn resolved(environment: &ProcessEnvironment) -> Self {
        resolve(environment)
    }

    #[cfg(test)]
    pub(crate) fn as_pairs(&self) -> Vec<(String, String)> {
        match &self.strategy {
            LocaleStrategy::Direct(locale) => vec![
                ("LANG".to_string(), locale.clone()),
                ("LC_CTYPE".to_string(), locale.clone()),
                ("LC_ALL".to_string(), locale.clone()),
            ],
            LocaleStrategy::HybridCType(locale) => vec![
                ("LANG".to_string(), "C".to_string()),
                ("LC_CTYPE".to_string(), locale.clone()),
            ],
            LocaleStrategy::LangCOnly => vec![("LANG".to_string(), "C".to_string())],
        }
    }

    pub(crate) fn for_each_pair(&self, mut visit: impl FnMut(&str, &str)) {
        match &self.strategy {
            LocaleStrategy::Direct(locale) => {
                visit("LANG", locale);
                visit("LC_CTYPE", locale);
                visit("LC_ALL", locale);
            }
            LocaleStrategy::HybridCType(locale) => {
                visit("LANG", "C");
                visit("LC_CTYPE", locale);
            }
            LocaleStrategy::LangCOnly => visit("LANG", "C"),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::LocaleEnvPlan;
    #[cfg(unix)]
    use super::LocaleStrategy;

    #[cfg(unix)]
    #[test]
    fn locale_env_plan_matches_direct_strategy_shape() {
        let plan = LocaleEnvPlan::from_strategy(LocaleStrategy::Direct("C.UTF-8".to_string()));
        assert_eq!(
            plan.as_pairs(),
            vec![
                ("LANG".to_string(), "C.UTF-8".to_string()),
                ("LC_CTYPE".to_string(), "C.UTF-8".to_string()),
                ("LC_ALL".to_string(), "C.UTF-8".to_string()),
            ]
        );
    }

    #[cfg(unix)]
    #[test]
    fn locale_env_plan_matches_hybrid_strategy_shape() {
        let plan =
            LocaleEnvPlan::from_strategy(LocaleStrategy::HybridCType("en_US.UTF-8".to_string()));
        assert_eq!(
            plan.as_pairs(),
            vec![
                ("LANG".to_string(), "C".to_string()),
                ("LC_CTYPE".to_string(), "en_US.UTF-8".to_string()),
            ]
        );
    }

    #[cfg(unix)]
    #[test]
    fn locale_env_plan_matches_lang_c_only_shape() {
        let plan = LocaleEnvPlan::from_strategy(LocaleStrategy::LangCOnly);
        assert_eq!(plan.as_pairs(), vec![("LANG".to_string(), "C".to_string())]);
    }

    #[cfg(windows)]
    #[test]
    fn windows_locale_env_plan_always_uses_c_utf8() {
        let plan = LocaleEnvPlan::resolved(&crate::config::ProcessEnvironment::default());
        assert_eq!(
            plan.as_pairs(),
            vec![
                ("LANG".to_string(), "C.UTF-8".to_string()),
                ("LC_CTYPE".to_string(), "C.UTF-8".to_string()),
                ("LC_ALL".to_string(), "C.UTF-8".to_string()),
            ]
        );
    }
}
