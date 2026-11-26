use portable_pty::CommandBuilder;

use crate::config::ProcessEnvironment;

const NORMALIZED_ENV: [(&str, &str); 7] = [
    ("NO_COLOR", "1"),
    ("TERM", "dumb"),
    ("COLORTERM", ""),
    ("PAGER", "cat"),
    ("GIT_PAGER", "cat"),
    ("GH_PAGER", "cat"),
    ("CODEX_CI", "1"),
];

pub(super) fn for_each_normalized_pair(
    environment: &ProcessEnvironment,
    mut visit: impl FnMut(&str, &str),
) {
    for (key, value) in NORMALIZED_ENV {
        visit(key, value);
    }
    super::super::locale::LocaleEnvPlan::resolved(environment).for_each_pair(visit);
}

pub(super) fn apply_overlay_builder(
    builder: &mut CommandBuilder,
    environment: &ProcessEnvironment,
) {
    apply_base_environment_builder(builder, environment);
    builder.env_remove("LANG");
    builder.env_remove("LC_CTYPE");
    builder.env_remove("LC_ALL");
    for_each_normalized_pair(environment, |key, value| builder.env(key, value));
}

pub(super) fn apply_overlay_std_command(
    command: &mut std::process::Command,
    environment: &ProcessEnvironment,
) {
    apply_base_environment_std_command(command, environment);
    command.env_remove("LANG");
    command.env_remove("LC_CTYPE");
    command.env_remove("LC_ALL");
    for_each_normalized_pair(environment, |key, value| {
        command.env(key, value);
    });
}

fn apply_base_environment_builder(builder: &mut CommandBuilder, environment: &ProcessEnvironment) {
    builder.env_clear();
    for (key, value) in environment.vars() {
        builder.env(key, value);
    }
}

fn apply_base_environment_std_command(
    command: &mut std::process::Command,
    environment: &ProcessEnvironment,
) {
    command.env_clear();
    for (key, value) in environment.vars() {
        command.env(key, value);
    }
}
