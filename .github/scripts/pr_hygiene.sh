#!/bin/sh
# Non-blocking pull request hygiene reminders (runs on trusted default-branch code only). gh and jq come with GitHub's
# runners; GH_TOKEN, GITHUB_REPOSITORY and GITHUB_EVENT_PATH come from the workflow. The description, branch and file
# names are the author's text: they only ever pass through jq and gh -f, never through the shell's own parsing.
set -eu

marker='<!-- barec-pr-hygiene -->'
number=$(jq -r '.pull_request.number // empty' "$GITHUB_EVENT_PATH")
[ -n "$number" ] || exit 0
repo=$GITHUB_REPOSITORY

pr=$(gh api "repos/$repo/pulls/$number")
files=$(gh api --paginate "repos/$repo/pulls/$number/files" --jq '.[].filename' | jq -R . | jq -s .)

# What the model sees: the prompt, the tool description, the status line, harness notes and the context block.
result=$(jq -n --argjson pr "$pr" --argjson files "$files" --arg marker "$marker" '
    def listed($paths): "`" + ($paths[:4] | join(", ")) + "`" + (if ($paths | length) > 4 then " ..." else "" end);
    ($pr.body // "") as $text
    | ($pr.head.ref // "") as $ref
    | [$files[] | select(. == "src/repl.c" or . == "src/render.c")] as $visual
    | [$files[] | select(IN("prompt.md", "src/agent.c", "src/bash.c", "src/chat.c", "src/session.c"))] as $core
    | [
        (if ($visual | length) > 0 and ($text | test("!\\[|<img\\b|user-attachments/assets/|"
                                                     + "\\.(?:png|jpe?g|gif|webp|mp4|mov|webm)\\b|```"; "i") | not)
         then "**Visual proof:** This PR changes the terminal interface files (\(listed($visual))). Please add a "
              + "brief before/after screenshot, terminal snippet, or short recording in the PR description."
         else empty end),
        (if any($files[]; . == "CHANGELOG.md") and ($ref | startswith("release/") | not)
         then "**CHANGELOG.md:** Ordinary PRs should leave `CHANGELOG.md` untouched to avoid merge conflicts; "
              + "maintainers update it at release time."
         else empty end),
        (if ($core | length) > 0
         then "**Model-facing core:** This PR touches files that hold what the model sees (\(listed($core))). "
              + "If what the model sees changed, please say so and attach benchmark evidence."
         else empty end)
      ] as $notes
    | {notes: ($notes | length),
       body: (if ($notes | length) == 0 then "\($marker)\nPR hygiene checks look good — thank you!\n"
              else "\($marker)\nThanks for the pull request! A few friendly reminders based on the files "
                   + "changed:\n\n"
                   + ($notes | map("- " + .) | join("\n"))
                   + "\n\n*(This comment updates automatically when you edit the PR description or push new "
                   + "commits.)*\n"
              end)}')
notes=$(printf '%s' "$result" | jq -r .notes)
body=$(printf '%s' "$result" | jq -r .body)

existing=$(gh api --paginate "repos/$repo/issues/$number/comments" \
    --jq '.[] | select((.body // "") | contains("<!-- barec-pr-hygiene -->")) | {id, body}' | head -n 1)

if [ -z "$existing" ]; then
    if [ "$notes" = 0 ]; then
        echo "pr-hygiene: noop"
        exit 0
    fi
    gh api "repos/$repo/issues/$number/comments" -f body="$body" > /dev/null
    echo "pr-hygiene: created"
    exit 0
fi
same=$(printf '%s' "$existing" | jq --arg body "$body" \
    'def trim: sub("^\\s+"; "") | sub("\\s+$"; ""); (.body | trim) == ($body | trim)')
if [ "$same" = true ]; then
    echo "pr-hygiene: unchanged"
    exit 0
fi
id=$(printf '%s' "$existing" | jq -r .id)
gh api -X PATCH "repos/$repo/issues/comments/$id" -f body="$body" > /dev/null
echo "pr-hygiene: updated"
