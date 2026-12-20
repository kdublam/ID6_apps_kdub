package main

import (
	"archive/zip"
	"bytes"
	"crypto/rand"
	_ "embed"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"path"
	"regexp"
	"strings"
)

//go:embed carplaydeck/base.zip
var carPlayBase []byte

const carPlaySHA256 = "3089b0a1e01ea14cfd2c3a678832042264180eac784efb360662fa062adcfd6c"
const carPlayScript = "carplay-advanced.sh"
const carPlayLive = "/var/opt/hmi/data/rw/Plugins/CarPlayMenu"

var carPlayHUDFiles = []string{
	"librghook.so", "librghook-kombi.so", "librghook-most.so", "librghook-both.so", "libcpprobe.so",
	"libcpreboot.so", "boot.sh", "restart.sh", "CarPlayMenu_ALL_Images.zip", "CarPlayMenu.manifest", "CarPlayMenu-hud.xml",
	"CarPlayMenu_ALL_Texts.zip", "libCarPlayMenu-hud.so",
}

func downloadCarPlay() (map[string][]byte, error) {
	return readCarPlayPayload(carPlayBase)
}

func readCarPlayPayload(data []byte) (map[string][]byte, error) {
	if digest(data) != carPlaySHA256 {
		return nil, errors.New("the upstream release checksum did not match")
	}
	archive, err := zip.NewReader(bytes.NewReader(data), int64(len(data)))
	if err != nil {
		return nil, err
	}
	entries := map[string]string{"nbtevo-carplay-advanced/" + carPlayScript: carPlayScript}
	for _, name := range carPlayHUDFiles {
		relative := "plugin/" + name
		entries["nbtevo-carplay-advanced/"+relative] = relative
	}
	files := make(map[string][]byte, len(entries))
	for _, entry := range archive.File {
		relative, wanted := entries[entry.Name]
		if !wanted {
			continue
		}
		if _, duplicate := files[relative]; duplicate || !entry.Mode().IsRegular() ||
			entry.UncompressedSize64 == 0 || entry.UncompressedSize64 > 1<<20 {
			return nil, fmt.Errorf("invalid release file %s", relative)
		}
		reader, err := entry.Open()
		if err != nil {
			return nil, err
		}
		content, err := io.ReadAll(io.LimitReader(reader, (1<<20)+1))
		reader.Close()
		if err != nil || uint64(len(content)) != entry.UncompressedSize64 {
			return nil, fmt.Errorf("could not verify release file %s", relative)
		}
		files[relative] = content
	}
	if len(files) != len(entries) {
		return nil, errors.New("the upstream release is incomplete")
	}
	const xml = "plugin/CarPlayMenu-hud.xml"
	const texts = "plugin/CarPlayMenu_ALL_Texts.zip"
	files[xml] = carPlayMenuControls(bytes.ReplaceAll(files[xml], []byte(`CarPlay Advanced Settings`), []byte(`CarPlayDeck`)))
	files[texts], err = carPlayMenuTitle(files[texts])
	if err != nil {
		return nil, err
	}
	files["plugin/restart.sh"] = carPlayMenuRestartScript()
	files[carPlayScript], err = carPlayInstallerRestart(files[carPlayScript])
	return files, err
}

// Key 1 is shared by the entry button and the main settings page in every locale.
var carPlayTitle = regexp.MustCompile(`(?m)^1=[^\r\n]*`)
var carPlayRestartTitle = regexp.MustCompile(`(?m)^6=[^\r\n]*`)

func carPlayMenuTitle(data []byte) ([]byte, error) {
	archive, err := zip.NewReader(bytes.NewReader(data), int64(len(data)))
	if err != nil {
		return nil, err
	}
	var output bytes.Buffer
	writer := zip.NewWriter(&output)
	for _, file := range archive.File {
		if !strings.HasSuffix(file.Name, ".txt") {
			if err := writer.Copy(file); err != nil {
				return nil, err
			}
			continue
		}
		localized, err := archive.Open(file.Name)
		if err != nil {
			return nil, err
		}
		content, err := io.ReadAll(localized)
		localized.Close()
		if err != nil {
			return nil, err
		}
		if !carPlayTitle.Match(content) {
			return nil, fmt.Errorf("missing menu title in %s", file.Name)
		}
		header := file.FileHeader
		dest, err := writer.CreateHeader(&header)
		if err != nil {
			return nil, err
		}
		content = carPlayTitle.ReplaceAll(content, []byte("1=CarPlayDeck"))
		content = carPlayRestartTitle.ReplaceAll(content, []byte("6=Restart iDrive"))
		if _, err := dest.Write(content); err != nil {
			return nil, err
		}
	}
	if err := writer.Close(); err != nil {
		return nil, err
	}
	return output.Bytes(), nil
}

func performCarPlay(r remoteRunner, preview bool) (string, error) {
	return performCarPlayAction(r, preview, false, "")
}

func performCarPlayAction(r remoteRunner, preview, removing bool, cluster string) (string, error) {
	if removing {
		installed, err := r.run("if test -e "+carPlayLive+"; then echo installed; fi", nil, 128)
		if err != nil {
			return "", err
		}
		if strings.TrimSpace(string(installed)) != "installed" {
			return "CarPlayDeck is not installed.", nil
		}
	}
	if _, err := r.run("test ! -L "+carPlayLive+" && { test ! -e "+carPlayLive+
		" || test -f "+carPlayLive+"/hud_only; }", nil, 512); err != nil {
		return "", errors.New("An existing CarPlay installation needs its original installer before installing CarPlayDeck.")
	}
	files, err := downloadCarPlay()
	if err != nil {
		return "", fmt.Errorf("could not obtain the CarPlayDeck package: %w", err)
	}
	var nonce [8]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return "", err
	}
	stage := "/fs/sda1/opt/id6apps-carplay-" + hex.EncodeToString(nonce[:])
	if !removing && cluster == "" {
		cluster = automaticCarPlayCluster(r, stage, files["plugin/libcpprobe.so"])
	}
	return installCarPlayDeck(r, stage, files, preview, removing, cluster)
}

func stageCarPlay(r remoteRunner, stage string, files map[string][]byte, preview bool) (string, error) {
	return stageCarPlayAction(r, stage, files, preview, false, "")
}

func carPlayDeckMessage(text string) string {
	return strings.NewReplacer("CarPlay Advanced Settings", "CarPlayDeck", "CarPlay Advanced", "CarPlayDeck").Replace(text)
}

func stageCarPlayAction(r remoteRunner, stage string, files map[string][]byte, preview, removing bool, cluster string) (string, error) {
	if _, err := r.run("umask 077; mkdir "+stage, nil, 512); err != nil {
		return "", fmt.Errorf("could not create the CarPlayDeck staging folder: %w", err)
	}
	cleanup := []string{"rm", "-f"}
	for name := range files {
		cleanup = append(cleanup, path.Join(stage, name))
	}
	defer func() {
		_, _ = r.run(strings.Join(cleanup, " ")+"; rmdir "+stage+"/plugin "+stage, nil, 512)
	}()
	if _, err := r.run("umask 077; mkdir "+stage+"/plugin", nil, 512); err != nil {
		return "", err
	}
	for name, content := range files {
		remotePath := path.Join(stage, name)
		if _, err := r.run("umask 077; set -C; cat > "+remotePath, content, 512); err != nil {
			return "", fmt.Errorf("could not stage %s: %w", name, err)
		}
		actual, err := r.run("cat "+remotePath, nil, len(content)+1)
		if err != nil || !bytes.Equal(content, actual) {
			return "", fmt.Errorf("CarPlayDeck upload verification failed for %s", name)
		}
	}
	action := "install"
	if removing {
		action = "uninstall"
	}
	command := "/bin/sh " + stage + "/" + carPlayScript + " " + action + " --kind id6 --mode hud --payload " + stage + "/plugin"
	if cluster != "" && !removing {
		command += " --cluster " + cluster
	}
	plan, err := r.run(command+" --dry-run", nil, 32<<10)
	if err != nil {
		return "", fmt.Errorf("CarPlayDeck preflight failed: %w\n%s", err, strings.TrimSpace(carPlayDeckMessage(string(plan))))
	}
	if preview {
		return carPlayDeckMessage(string(plan)) + "\nPreview complete. Temporary upload files are removed.", nil
	}
	output, err := r.run(command, nil, 32<<10)
	if err != nil {
		return "", fmt.Errorf("CarPlayDeck reported an operation error. Check the on-unit backups under /var/opt/carplay-advanced-backups before retrying: %w\n%s", err, strings.TrimSpace(carPlayDeckMessage(string(output))))
	}
	if removing {
		if _, err := r.run("test ! -e "+carPlayLive, nil, 512); err != nil {
			return "", errors.New("CarPlayDeck removal did not verify.")
		}
		return carPlayDeckMessage(string(output)) + "\nCarPlayDeck removed. Restart iDrive.", nil
	}
	if _, err := r.run("test -f "+carPlayLive+"/hud_only && test -f "+carPlayLive+"/librghook.so", nil, 512); err != nil {
		return "", errors.New("CarPlayDeck did not verify after installation. Inspect the on-unit backup before retrying.")
	}
	if _, err := r.run("cat > /var/opt/hmi/data/rw/carplaymenu/hud_car", []byte("auto"), 512); err != nil {
		return "", fmt.Errorf("CarPlayDeck installed but automatic HUD setting could not be saved: %w", err)
	}
	return carPlayDeckMessage(string(output)) + "\nRestart iDrive while parked to load CarPlayDeck under Media/Radio.", nil
}

var carPlayRemovedButtons = regexp.MustCompile(`(?s)<button\b[^>]*action="(?:120|144)"[^>]*/>`)
var carPlayExtendedButton = regexp.MustCompile(`(?s)<checkbox\b[^>]*action="200"[^>]*/>`)

func carPlayMenuControls(data []byte) []byte { return carPlayRemovedButtons.ReplaceAll(data, nil) }

// Use the same application reset as iDrive Appearance, with the system library
// paths required by the head unit's native OnOff command.
const carPlayAppReset = `restart_idrive() {
    export LD_LIBRARY_PATH=/opt/car/lib:/opt/core/lib:/opt/sys/lib:/lib:/usr/lib:/boot/lib:/fs/sda0/lib
    for command_path in /opt/car/bin/OnOffDSICommander /opt/core/bin/OnOffDSICommander; do
        if [ -x "$command_path" ]; then
            "$command_path" appreset && return 0
        fi
    done
    if [ -x /net/hu-jacinto/opt/car/bin/OnOffDSICommander ] && [ -x /bin/on ]; then
        /bin/on -f hu-jacinto /opt/car/bin/OnOffDSICommander appreset && return 0
    fi
    echo "OnOffDSICommander application reset unavailable."
    return 1
}
`

func carPlayMenuRestartScript() []byte {
	return []byte("#!/bin/ksh\n" + carPlayAppReset +
		"sleep 1\nrestart_idrive >> /dev/shmem/carplaymenu.log 2>&1\n")
}

func carPlayInstallerRestart(script []byte) ([]byte, error) {
	const start = "restart_unit() {"
	const end = "\n}\n\nusage() {"
	before, rest, found := strings.Cut(string(script), start)
	if !found {
		return nil, errors.New("CarPlayDeck installer restart function is missing")
	}
	_, after, found := strings.Cut(rest, end)
	if !found {
		return nil, errors.New("CarPlayDeck installer restart function is incomplete")
	}
	replacement := carPlayAppReset + `restart_unit() {
    say "Restarting the head unit (OnOffDSICommander appreset). The SSH connection may close."
    if [ "$LOCKED" -eq 1 ] && ! release_lock; then
        say 'Files changed, but the lock cannot be released.'
        exit 3
    fi
    if command -v sync >/dev/null 2>&1; then sync || exit 3; fi
    restart_idrive || exit 3
}
`
	updated := before + replacement + "\nusage() {" + after
	updated = strings.ReplaceAll(updated,
		"OnOffDSICommander appreset, or the plugin's libcpreboot.so",
		"OnOffDSICommander appreset")
	return []byte(updated), nil
}

func automaticCarPlayCluster(r remoteRunner, stage string, probe []byte) string {
	path := stage + "-cluster-probe"
	if _, err := r.run("umask 077; set -C; cat > "+path, probe, 512); err != nil {
		return ""
	}
	defer r.run("rm -f "+path, nil, 512)
	data, err := r.run("cat "+path, nil, len(probe)+1)
	if err != nil || !bytes.Equal(data, probe) {
		return ""
	}
	output, err := r.run("LD_PRELOAD="+path+" /bin/cat </dev/null", nil, 1024)
	if err == nil && strings.HasPrefix(strings.TrimSpace(string(output)), "kombi=1") {
		return "kombi"
	}
	if err == nil && strings.HasPrefix(strings.TrimSpace(string(output)), "kombi=0") {
		return "most"
	}
	return ""
}
