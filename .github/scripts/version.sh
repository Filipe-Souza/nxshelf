#!/usr/bin/env bash
# Works out which version a build gets from the git ref being built.
#
#   refs/tags/v1.2.3        -> release 1.2.3
#   refs/tags/v1.2.3-rc.1   -> pre-release 1.2.3-rc.1
#   anything else           -> development build, the Makefile's default
#
# Prints "version=..." and "prerelease=true|false", the format GitHub Actions
# reads from $GITHUB_OUTPUT. Usage: version.sh <git ref>
set -euo pipefail
cd "$(dirname "$0")/../.."

ref="${1:?usage: version.sh <git ref>}"

if [[ "$ref" != refs/tags/* ]]; then
    version="$(sed -n 's/^APP_VERSION[[:space:]]*:=[[:space:]]*//p' Makefile)"
    [ -n "$version" ] || { echo "no APP_VERSION in the Makefile" >&2; exit 1; }
    echo "version=$version"
    echo "prerelease=false"
    exit 0
fi

tag="${ref#refs/tags/}"

# Semantic Versioning 2.0.0: three numbers without leading zeros, then an
# optional pre-release made of dot-separated identifiers. Build metadata
# ("+...") is left out on purpose: it would not tell two releases apart.
num='(0|[1-9][0-9]*)'
ident='(0|[1-9][0-9]*|[0-9]*[A-Za-z-][0-9A-Za-z-]*)'
semver="^v${num}\.${num}\.${num}(-${ident}(\.${ident})*)?\$"

if [[ ! "$tag" =~ $semver ]]; then
    echo "tag '$tag' is not a semantic version; use vMAJOR.MINOR.PATCH, for example v1.2.0 or v1.2.0-rc.1" >&2
    exit 1
fi

version="${tag#v}"

# The console stores the version in a 16-byte field, so 15 characters is all
# that fits.
if (( ${#version} > 15 )); then
    echo "version '$version' is ${#version} characters long; the console's title record holds 15" >&2
    exit 1
fi

echo "version=$version"
if [[ "$version" == *-* ]]; then
    echo "prerelease=true"
else
    echo "prerelease=false"
fi
