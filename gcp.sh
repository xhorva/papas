# Helper commands for the papas GCP servers.
# Source this file (don't execute it) so the commands exist in your current shell:
#   source gcp.sh      (or: . gcp.sh)

GCP_PROJECT="magnetic-rite-477209-p0"
GCP_ZONE="europe-central2-a"

# conn SERVER_NAME: open an SSH session through IAP.
conn() {
    if [[ $# -ne 1 ]]; then
        echo "usage: conn SERVER_NAME" >&2
        return 2
    fi
    gcloud compute ssh "$1" --zone="$GCP_ZONE" --tunnel-through-iap
}

# send SERVER_NAME FILE...: copy one or more files to the server's home directory.
send() {
    if [[ $# -lt 2 ]]; then
        echo "usage: send SERVER_NAME FILE..." >&2
        return 2
    fi
    local server="$1"
    shift
    gcloud compute scp --tunnel-through-iap --project="$GCP_PROJECT" \
        --zone="$GCP_ZONE" "$@" "$server:~"
}

# tag SERVER_NAME: add the "papas" network tag to the instance.
tag() {
    if [[ $# -ne 1 ]]; then
        echo "usage: tag SERVER_NAME" >&2
        return 2
    fi
    gcloud compute instances add-tags "$1" --tags=papas --zone="$GCP_ZONE"
}
