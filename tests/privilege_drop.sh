#!/usr/bin/env bash
#
# Integration test for the privilege drop of `oxphp serve` and `oxphp run`.
#
# The drop needs root and a given set of capabilities, so it runs in containers
# against a built OxPHP image: the default drop to www-data where the kernel
# allows it and where it refuses, `--user=root`, and an explicit `--user`.
# The identity is read from /proc, not inferred from the process having started.
#
# Usage: tests/privilege_drop.sh [IMAGE_REF]   (default: oxphp-oxphp:latest)
set -u

IMAGE="${1:-oxphp-oxphp:latest}"
NAME="oxphp-privdrop-$$"
PASS=0
FAIL=0
TMP="$(mktemp -d)"

ok()   { printf '  \033[32mPASS\033[0m %s\n' "$1"; PASS=$((PASS + 1)); }
bad()  { printf '  \033[31mFAIL\033[0m %s\n' "$1"; FAIL=$((FAIL + 1)); }
skip() { printf '  \033[33mSKIP\033[0m %s\n' "$1"; }

cleanup() {
	docker rm -f "$NAME" >/dev/null 2>&1
	rm -rf "$TMP"
}
trap cleanup EXIT

# The dev image preloads as www-data, which PHP does in a child process that
# switches to that user itself and so needs the capabilities taken away here.
printf 'opcache.preload =\n' >"$TMP/no-preload.ini"
echo '<?php echo "served";' >"$TMP/probe.php"
cat >"$TMP/child.php" <<'PHP'
<?php
// Starts PHP_BINARY as a direct child, without a shell in between, and prints
// what the child wrote to its stderr.
$p = proc_open([PHP_BINARY, '-r', 'echo "child-ran";'], [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes);
echo stream_get_contents($pipes[1]), '|', stream_get_contents($pipes[2]), '|';
proc_close($p);
PHP
# Runs its arguments as root of a user namespace that maps only root. The mapping
# is written from outside the namespace, which leaves setgroups() allowed in it.
cat >"$TMP/userns.sh" <<'SH'
unshare -U sh -c 'until [ "$(id -u)" = 0 ]; do sleep 0.1; done; exec "$@"' sh "$@" &
until echo '0 0 1' 2>/dev/null >/proc/$!/gid_map; do sleep 0.1; done
echo '0 0 1' >/proc/$!/uid_map
wait $!
SH
chmod -R a+rX "$TMP"

# The image may set USER (the dev image does), so root is asked for.
COMMON=(--user 0:0 -e LISTEN_ADDR=0.0.0.0:80
	-v "$TMP/no-preload.ini:/usr/local/etc/php/conf.d/zz-no-preload.ini:ro"
	-v "$TMP/probe.php:/var/www/html/public/probe.php:ro"
	-v "$TMP/child.php:/cli/child.php:ro"
	-v "$TMP/userns.sh:/cli/userns.sh:ro")

# A list of ids, sorted. musl lists the primary group twice when /etc/group names
# the user in it too.
unique() { tr ' ' '\n' | sort -nu | xargs; }

NO_CAPS=(--cap-drop ALL --cap-add NET_BIND_SERVICE)

WWW_UID="$(docker run --rm "$IMAGE" id -u www-data)"
WWW_GROUPS="$(docker run --rm "$IMAGE" id -G www-data | unique)"

# [PREP=<shell commands>] serve <docker options>... -- <oxphp serve options>...
# Starts the server, after PREP in the same container; fails like answers().
serve() {
	local opts=()
	while [ "$1" != "--" ]; do opts+=("$1"); shift; done
	shift
	docker rm -f "$NAME" >/dev/null 2>&1
	docker run -d --name "$NAME" \
		"${COMMON[@]}" ${opts[@]+"${opts[@]}"} "$IMAGE" \
		sh -c "${PREP:+$PREP; }exec oxphp serve \"\$@\"" sh "$@" >/dev/null || return 1
	answers
}

# Fails when the server exits or does not answer within 20 s. Asked from inside
# the container, so no host port is involved.
answers() {
	local deadline=$((SECONDS + 20))
	while [ "$SECONDS" -lt "$deadline" ]; do
		[ "$(docker inspect -f '{{.State.Running}}' "$NAME")" = "true" ] || return 1
		[ "$(docker exec "$NAME" php -n -r 'echo @file_get_contents("http://127.0.0.1/probe.php");' 2>/dev/null)" = "served" ] && return 0
		sleep 0.2
	done
	return 1
}

# Real, effective, saved and filesystem ids of the server, and its groups.
ids()    { docker exec --user 0:0 "$NAME" awk -v k="$1:" '$1 == k {print $2, $3, $4, $5}' /proc/1/status; }
groups() { docker exec --user 0:0 "$NAME" awk '$1 == "Groups:" {$1 = ""; print}' /proc/1/status | xargs; }
logs()   { docker logs "$NAME" 2>/dev/null; }
event()  { logs | grep -F "\"event\":\"$1\""; }
errors() { docker logs "$NAME" 2>&1 >/dev/null; }
last()   { errors | tail -1; }

echo "== privilege drop ($IMAGE) =="

# 1. The kernel allows the drop, with Docker's default capabilities and with only
#    those the drop and the port need; the process holds none of them afterwards,
#    and has www-data's groups instead of those it started with.
allowed() {
	local title="$1" caps
	shift
	if ! serve --group-add 4242 "$@" --; then
		bad "$title: no answer ($(last))"
		return
	fi
	caps="$(docker exec --user 0:0 "$NAME" awk '$1 == "CapPrm:" || $1 == "CapEff:" {print $2}' /proc/1/status | xargs)"
	{ [ "$(ids Uid)" = "$WWW_UID $WWW_UID $WWW_UID $WWW_UID" ] && [ "$(ids Gid)" = "$WWW_UID $WWW_UID $WWW_UID $WWW_UID" ] \
		&& [ "$(groups | unique)" = "$WWW_GROUPS" ] && [ "$caps" = "0000000000000000 0000000000000000" ] \
		&& [ -n "$(event privilege_drop)" ] && [ -z "$(event privilege_drop_refused)" ]; } \
		&& ok "$title: drops to www-data" \
		|| bad "$title (uid='$(ids Uid)' gid='$(ids Gid)' groups='$(groups)' caps='$caps')"
}
allowed "default capabilities"
allowed "only SETUID, SETGID, NET_BIND_SERVICE" "${NO_CAPS[@]}" --cap-add SETUID --cap-add SETGID

# The groups the server starts with: those of root in the image, and 4242, which
# is in no /etc/group and so is lost by anything that rebuilds the list.
START_GROUPS="$(docker run --rm --user 0:0 --group-add 4242 "$IMAGE" awk '$1 == "Groups:" {$1 = ""; print}' /proc/self/status | xargs)"
case " $START_GROUPS " in
	*" 4242 "*) ;;
	*) bad "premise: --group-add 4242 has no effect (groups='$START_GROUPS')" ;;
esac

# 2. The kernel refuses it: the server warns and serves as root, with the gid and
#    groups it started with. Without SETGID the first call is refused; without
#    SETUID the last one is, after the groups and the gid have changed.
refused() {
	local title="$1" reason="$2"
	shift 2
	if ! serve --group-add 4242 "$@" --; then
		bad "$title: no answer ($(last))"
		return
	fi
	{ [ "$(ids Uid)" = "0 0 0 0" ] && [ "$(ids Gid)" = "0 0 0 0" ] && [ "$(groups)" = "$START_GROUPS" ]; } \
		&& ok "$title: serves as root with its own groups" \
		|| bad "$title identity (uid='$(ids Uid)' gid='$(ids Gid)' groups='$(groups)' want='$START_GROUPS')"
	# "restoring" would report a failed attempt to put the groups back.
	{ event privilege_drop_refused | grep '"level":"WARN"' | grep -v restoring | grep -q "$reason"; } && [ -z "$(event privilege_drop)" ] && [ -z "$(errors)" ] \
		&& ok "$title: the reason is in the JSON log, and only there" \
		|| bad "$title log (got '$(event privilege_drop_refused)' stderr='$(errors)')"
}
refused "cap-drop ALL" "initgroups failed" "${NO_CAPS[@]}"
refused "cap-drop SETGID" "initgroups failed" --cap-drop SETGID
refused "cap-drop SETUID" "setuid($WWW_UID) failed" --cap-drop SETUID

#    A log level that drops warnings does not hide it: the text goes to stderr.
if serve "${NO_CAPS[@]}" -e LOG_LEVEL=error --; then
	{ [ "$(ids Uid)" = "0 0 0 0" ] && [ -z "$(logs)" ] && [ "$(errors | grep -c 'initgroups failed')" = "1" ]; } \
		&& ok "cap-drop ALL, LOG_LEVEL=error: the reason is on stderr" \
		|| bad "cap-drop ALL, LOG_LEVEL=error (uid='$(ids Uid)' log='$(logs)' stderr='$(errors)')"
else
	bad "cap-drop ALL, LOG_LEVEL=error: no answer ($(last))"
fi

#    Without a www-data account there is nothing to drop to, with the same outcome.
NO_ACCOUNT="sed -i '/^www-data:/d' /etc/passwd"
if PREP="$NO_ACCOUNT" serve --; then
	{ [ "$(ids Uid)" = "0 0 0 0" ] && event privilege_drop_unavailable | grep -q '"level":"WARN"' && [ -z "$(errors)" ]; } \
		&& ok "no www-data account: serves as root and logs why" \
		|| bad "no www-data account (uid='$(ids Uid)' log='$(event privilege_drop_unavailable)' stderr='$(errors)')"
else
	bad "no www-data account: no answer ($(last))"
fi

#    A drop that fails for another reason is not a refusal, and must not end in a
#    root server. Here the capabilities are there and /etc/group cannot be read:
#    musl reports that, glibc goes on with the primary group alone.
if PREP="chmod 640 /etc/group; chown 4321:4321 /etc/group" \
	serve "${NO_CAPS[@]}" --cap-add SETUID --cap-add SETGID --cap-add CHOWN --; then
	[ "$(ids Uid)" = "$WWW_UID $WWW_UID $WWW_UID $WWW_UID" ] \
		&& ok "unreadable /etc/group: drops to www-data" \
		|| bad "unreadable /etc/group: serves with uid='$(ids Uid)' ($(event privilege_drop_refused))"
else
	code="$(docker inspect -f '{{.State.ExitCode}}' "$NAME")"
	{ [ "$code" = "1" ] && event privilege_drop_failed | grep -q "initgroups failed: Permission denied"; } \
		&& ok "unreadable /etc/group: exits with 1 and logs why" \
		|| bad "unreadable /etc/group (code=$code last='$(last)')"
fi

# 3. --user=root keeps root, and needs no capability to change nothing. Nothing is
#    dropped, so the log does not say so.
for spec in root 0; do
	if serve --group-add 4242 "${NO_CAPS[@]}" -- "--user=$spec"; then
		{ [ "$(ids Uid)" = "0 0 0 0" ] && [ "$(groups)" = "$START_GROUPS" ] && [ -z "$(event privilege_drop_refused)" ] \
			&& [ -z "$(event privilege_drop)" ] && [ -n "$(event privilege_drop_opted_out)" ]; } \
			&& ok "--user=$spec without capabilities: stays root" \
			|| bad "--user=$spec (uid='$(ids Uid)' groups='$(groups)' log='$(logs | grep privilege_drop)')"
	else
		bad "--user=$spec without capabilities: no answer ($(last))"
	fi
done

#    Root with another group is not `--user=root`, so the warning names the
#    --user that keeps that identity. Followed, it starts the server.
if serve --user "0:$WWW_UID" "${NO_CAPS[@]}" --; then
	advice="$(event privilege_drop_refused | grep -o -- '--user=[0-9:]*')"
	if [ "$advice" = "--user=0:$WWW_UID" ] && serve --user "0:$WWW_UID" "${NO_CAPS[@]}" -- "$advice"; then
		{ [ "$(ids Gid)" = "$WWW_UID $WWW_UID $WWW_UID $WWW_UID" ] && [ -z "$(event privilege_drop_refused)" ]; } \
			&& ok "root with another group: the advised $advice keeps it" \
			|| bad "advised $advice (gid='$(ids Gid)')"
	else
		bad "root with another group: advised '$advice' ($(last))"
	fi
else
	bad "root with another group: no answer ($(last))"
fi

#    It is only the current identity that changes nothing: the same user with
#    another group, or the same group with another user, is still switched to.
#    Only the second one is a drop.
for spec in "0:$WWW_UID privilege_drop_opted_out" "$WWW_UID:0 privilege_drop"; do
	logged="${spec#* }"
	spec="${spec% *}"
	u="${spec%:*}"
	g="${spec#*:}"
	if serve -- "--user=$spec"; then
		{ [ "$(ids Uid)" = "$u $u $u $u" ] && [ "$(ids Gid)" = "$g $g $g $g" ] \
			&& [ "$(logs | grep -o '"event":"privilege_drop[a-z_]*"')" = "\"event\":\"$logged\"" ]; } \
			&& ok "--user=$spec: switches" \
			|| bad "--user=$spec (uid='$(ids Uid)' gid='$(ids Gid)' log='$(logs | grep privilege_drop)')"
	else
		bad "--user=$spec: no answer ($(last))"
	fi
done

# 4. Another explicit user is fail-fast, with the reason in the JSON log.
if serve "${NO_CAPS[@]}" -- --user=www-data; then
	bad "--user=www-data without capabilities: the server started"
else
	code="$(docker inspect -f '{{.State.ExitCode}}' "$NAME")"
	{ [ "$code" = "1" ] && event privilege_drop_failed | grep '"level":"ERROR"' | grep -q "initgroups failed"; } \
		&& ok "--user=www-data without capabilities: exits with 1 and logs why" \
		|| bad "--user=www-data (code=$code last='$(last)')"
fi

# 5. `run` keeps going as root as well, and says so once on stderr: a child
#    started through PHP_BINARY prints nothing its caller did not ask for.
STATUS='foreach (file("/proc/self/status") as $l) if (str_starts_with($l, "Uid:")) echo strtok($l, "\t"), strtok("\t");'
out="$(docker run --rm "${COMMON[@]}" "${NO_CAPS[@]}" "$IMAGE" oxphp -r "$STATUS" 2>"$TMP/err")"; code=$?
{ [ "$out" = "Uid:0" ] && [ $code -eq 0 ] && [ "$(grep -c 'initgroups failed' "$TMP/err")" = "1" ]; } \
	&& ok "run, cap-drop ALL: runs as root and warns on stderr" \
	|| bad "run, cap-drop ALL (out='$out' code=$code err='$(cat "$TMP/err")')"

out="$(docker run --rm "${COMMON[@]}" "$IMAGE" sh -c "$NO_ACCOUNT; exec oxphp -r \"\$1\"" sh "$STATUS" 2>"$TMP/err")"; code=$?
{ [ "$out" = "Uid:0" ] && [ $code -eq 0 ] && [ "$(grep -c "user 'www-data' not found" "$TMP/err")" = "1" ]; } \
	&& ok "run, no www-data account: runs as root and warns on stderr" \
	|| bad "run, no www-data account (out='$out' code=$code err='$(cat "$TMP/err")')"

#    In a user namespace the capabilities are there, and www-data has no id.
if docker run --rm "${COMMON[@]}" --security-opt seccomp=unconfined "$IMAGE" unshare -U true >/dev/null 2>&1; then
	out="$(docker run --rm "${COMMON[@]}" --security-opt seccomp=unconfined "$IMAGE" \
		timeout 20 sh /cli/userns.sh oxphp -r "$STATUS" 2>"$TMP/err")"; code=$?
	{ [ "$out" = "Uid:0" ] && [ $code -eq 0 ] && [ "$(grep -c 'initgroups failed: Invalid argument' "$TMP/err")" = "1" ]; } \
		&& ok "run, user namespace that maps only root: runs as root and warns on stderr" \
		|| bad "run, user namespace (out='$out' code=$code err='$(cat "$TMP/err")')"
else
	skip "user namespace that maps only root: not allowed on this host"
fi

out="$(docker run --rm "${COMMON[@]}" "${NO_CAPS[@]}" "$IMAGE" oxphp run /cli/child.php 2>"$TMP/err")"; code=$?
{ [ "$out" = "child-ran||" ] && [ $code -eq 0 ] && [ "$(grep -c 'initgroups failed' "$TMP/err")" = "1" ]; } \
	&& ok "run, cap-drop ALL: a PHP_BINARY child does not repeat the warning" \
	|| bad "run child (out='$out' code=$code err='$(cat "$TMP/err")')"

out="$(docker run --rm "${COMMON[@]}" "$IMAGE" oxphp -r "$STATUS" 2>"$TMP/err")"; code=$?
{ [ "$out" = "Uid:$WWW_UID" ] && [ $code -eq 0 ] && [ ! -s "$TMP/err" ]; } \
	&& ok "run, default capabilities: drops to www-data, silent" \
	|| bad "run, default capabilities (out='$out' code=$code err='$(cat "$TMP/err")')"

# 6. Starts that need util-linux's setpriv, which only the Debian image has.
#
#    A drop that leaves a way back to root is not a refusal, and stays fatal: with
#    no_setuid_fixup the process keeps CAP_SETUID across setuid().
#
#    A process whose real ids are not root's, as of a setuid-root program, does not
#    run as root yet, so --user=root still switches them. Such a process ignores
#    LD_LIBRARY_PATH, hence ldconfig for the libraries in /usr/local/lib.
if docker run --rm --user 0:0 "$IMAGE" setpriv --securebits=+no_setuid_fixup true >/dev/null 2>&1; then
	docker rm -f "$NAME" >/dev/null 2>&1
	docker run --name "$NAME" "${COMMON[@]}" "$IMAGE" \
		timeout 15 setpriv --securebits=+no_setuid_fixup oxphp serve >/dev/null 2>&1; code=$?
	{ [ $code -eq 1 ] && event privilege_drop_failed | grep -q "regained root"; } \
		&& ok "default drop that can be undone: exits with 1" \
		|| bad "default drop that can be undone (code=$code last='$(last)')"

	for real in "--ruid=$WWW_UID" "--rgid=$WWW_UID --keep-groups"; do
		docker rm -f "$NAME" >/dev/null 2>&1
		docker run -d --name "$NAME" "${COMMON[@]}" "$IMAGE" \
			sh -c "ldconfig; exec setpriv $real oxphp serve --user=root" >/dev/null
		if answers; then
			{ [ "$(ids Uid)" = "0 0 0 0" ] && [ "$(ids Gid)" = "0 0 0 0" ]; } \
				&& ok "--user=root started with $real: switches the real id" \
				|| bad "--user=root with $real (uid='$(ids Uid)' gid='$(ids Gid)')"
		else
			bad "--user=root with $real: no answer ($(last))"
		fi
	done
else
	skip "drop that can be undone, --user=root with other real ids: no setpriv --securebits in this image"
fi

echo "== $PASS passed, $FAIL failed =="
[ "$FAIL" -eq 0 ]
