#!/usr/bin/env bash
set -euo pipefail

if ! run_ids=$(
  gh api --paginate --method GET "repos/$GITHUB_REPOSITORY/actions/artifacts" \
    -f name="$ARTIFACT_NAME" -f per_page=100 |
    jq -r --arg repository_id "$GITHUB_REPOSITORY_ID" '
      .artifacts[] | select(.expired == false) | .workflow_run
      | select((.head_repository_id | tostring) == $repository_id)
      | select(.head_branch == "main" or .head_branch == "release/v0.6.0")
      | .id'
); then
  echo "::warning::Could not list prebuilt gRPC artifacts"
  exit 0
fi

while IFS= read -r run_id; do
  [[ -n "$run_id" ]] || continue
  # Artifact metadata alone cannot distinguish push and pull request runs.
  if ! producer=$(gh api "repos/$GITHUB_REPOSITORY/actions/runs/$run_id" \
    --jq '[.event, .path] | join(" ")'); then
    continue
  fi
  [[ "$producer" == "push .github/workflows/ci.yml" ]] || continue

  if [[ "$CACHE_HIT" != "true" ]]; then
    staging=$(mktemp -d "${INSTALL_PREFIX}.XXXXXX")
    if ! (
      trap 'rm -rf -- "$staging"' EXIT
      gh run download "$run_id" --repo "$GITHUB_REPOSITORY" \
        --name "$ARTIFACT_NAME" --dir "$staging" &&
        mkdir "$staging/prefix" &&
        tar -xzf "$staging/grpc.tar.gz" -C "$staging/prefix" &&
        test -x "$staging/prefix/bin/protoc" &&
        test -x "$staging/prefix/bin/grpc_cpp_plugin" &&
        test -f "$staging/prefix/lib/cmake/grpc/gRPCConfig.cmake" &&
        test -f "$staging/prefix/share/a2a-grpc/installed" &&
        mv "$staging/prefix" "$INSTALL_PREFIX"
    ); then
      echo "::warning::Could not restore prebuilt gRPC from run $run_id"
      continue
    fi
    echo "Restored prebuilt gRPC from CI run $run_id"
  fi

  echo "available=true" >> "$GITHUB_OUTPUT"
  exit 0
done <<< "$run_ids"
