#!/bin/bash
# Puts the built disk image on GitHub. Called by .github/workflows/release.yml.
#
# A pushed tag: publishes the tag's release. If the tag already has a release,
# its title and notes stay and it gets the files.
# A run by hand: opens a draft release, or renews the files of the one that is
# there.
#
# Needs VERSION, DEFAULT_BRANCH, GH_TOKEN, GH_REPO, dist/*.dmg with its .sha256,
# and the GITHUB_* variables of a workflow run, in a checkout of the built
# commit. PRERELEASE=true marks a version without a suffix as a pre-release too.

set -euo pipefail
shopt -s nullglob

fail() {
    echo "::error::$1"
    exit 1
}

images=(dist/*.dmg)
sums=(dist/*.sha256)
if [ "${#images[@]}" -ne 1 ] || [ "${#sums[@]}" -ne 1 ]; then
    fail "expected exactly one DMG and one checksum under dist/"
fi
image="${images[0]}"
sum="${sums[0]}"

expected="$(awk '{ print $1; exit }' "${sum}")"
actual="$(shasum -a 256 "${image}" | awk '{ print $1 }')"
if [ -z "${expected}" ] || [ "${expected}" != "${actual}" ]; then
    fail "${image} does not match its checksum"
fi

tag="v${VERSION}"
commit="$(git rev-parse HEAD)"
# A SemVer pre-release suffix (1.0.0-beta.1) is never published as the latest
# release, whatever the checkbox says.
kind=()
if [ "${PRERELEASE:-}" = "true" ] || [[ "${VERSION}" == *-* ]]; then
    kind=(--prerelease)
fi

exists=false
if gh release view "${tag}" >/dev/null 2>&1; then
    exists=true
fi
field() {
    gh release view "${tag}" --json "$1" --jq "$2"
}

footer="For Apple Silicon Macs. This build is ad-hoc signed and is not notarized: Gatekeeper does not treat a downloaded copy as a trusted app. The \`.sha256\` file is the SHA-256 of the disk image."
notes="$(mktemp)"

if [ "${GITHUB_EVENT_NAME}" != "push" ]; then
    if git ls-remote --exit-code origin "refs/tags/${tag}" >/dev/null; then
        fail "the tag ${tag} exists. Run the tag's own workflow again, or use a new version."
    fi
    # A draft creates no tag: GitHub shows it as "untagged-<id>" and creates
    # the tag on publish, at --target. Pin the target to the commit this DMG
    # was built from, not the branch tip at publish time.
    if [ "${exists}" = "true" ]; then
        gh release upload "${tag}" "${image}" "${sum}" --clobber
        gh release edit "${tag}" --target "${commit}" ${kind[@]+"${kind[@]}"}
        echo "Renewed the files of the draft ${tag}."
    else
        printf '%s\n' "${footer}" > "${notes}"
        gh release create "${tag}" "${image}" "${sum}" --draft --target "${commit}" \
            --title "Vitreo ${VERSION}" --notes-file "${notes}" ${kind[@]+"${kind[@]}"}
    fi
    exit 0
fi

# The checkout can leave a lightweight copy of an annotated tag. Without the
# tag's own object its message would be the commit's.
git fetch --quiet --force --depth=1 origin "refs/tags/${tag}:refs/tags/${tag}"
if [ "$(git rev-parse "refs/tags/${tag}^{commit}")" != "${commit}" ]; then
    fail "${tag} was moved to another commit during the build. The run for the new commit releases it."
fi

if [ "${exists}" = "true" ]; then
    draft="$(field isDraft .isDraft)"
    # Publishing a draft from a run by hand creates the tag, which starts this
    # run. That draft names this commit and has the files people download.
    if [ "${draft}" = "false" ] && [ "$(field targetCommitish .targetCommitish)" = "${commit}" ] &&
        [ "$(field assets '[.assets[].name | select(endswith(".dmg") or endswith(".sha256"))] | length')" -ge 2 ]; then
        echo "::notice::${tag} is already released with its files."
        exit 0
    fi
    # The mark goes first: a run that ends before the upload is repeated in full.
    # GitHub refuses an edit whose target has other workflow files than the
    # default branch; the tag keeps its commit whatever the target is.
    if [ "${draft}" = "false" ] && [ "${#kind[@]}" -gt 0 ]; then
        gh release edit "${tag}" --target "${DEFAULT_BRANCH}" "${kind[@]}"
    fi
    gh release upload "${tag}" "${image}" "${sum}" --clobber
    # A draft can be left over from a run that was cut short.
    if [ "${draft}" = "true" ]; then
        gh release edit "${tag}" --draft=false --target "${DEFAULT_BRANCH}" ${kind[@]+"${kind[@]}"}
    fi
    echo "Added the files to the release ${tag}."
    exit 0
fi

git for-each-ref "refs/tags/${tag}" --format='%(contents:subject)%0a%0a%(contents:body)' > "${notes}"
printf '\n---\n\n%s\n' "${footer}" >> "${notes}"
gh release create "${tag}" "${image}" "${sum}" --verify-tag \
    --title "Vitreo ${VERSION}" --notes-file "${notes}" ${kind[@]+"${kind[@]}"}
