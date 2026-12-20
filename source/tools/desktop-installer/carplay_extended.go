package main

import (
	"archive/zip"
	"bytes"
	_ "embed"
	"fmt"
	"io"
	"strings"
)

//go:embed carplaydeck/extended.zip
var extendedBundle []byte

const extendedDir = "/fs/sda1/opt/carplaydeck-extended"

// These all identify the tested iAP2 ABI shared by the G30 and G01 firmware.
func extendedCompatible(r remoteRunner) bool {
	for path, hash := range map[string]string{
		"/fs/sda0/opt/conn/bin/carplay/mm-ipod":      "d3f7c8973feff37d512ba92baaf42d40ce8a2626fe38fdf17e7da10db320bb36f",
		"/opt/conn/lib/carplay/ipod-drvr-iap2.so":    "3512652c1d88a26512f82548327090c2a4f174680a4eaf23dfcceaeb82aaea4c",
		"/opt/conn/lib/carplay/ipod-transport-bt.so": "ceff2f83234477c4856e34b938f2b213a46c00eaac492ed6c54ab4f5577e7701",
	} {
		data, err := r.run("cat "+path, nil, 4<<20)
		if err != nil || digest(data) != hash {
			return false
		}
	}
	return true
}

func installStandardOrExtended(r remoteRunner, stage string, base map[string][]byte, preview bool, cluster string) (string, error) {
	if cluster != "kombi" || !extendedCompatible(r) {
		return stageCarPlayAction(r, stage, base, preview, false, cluster)
	}
	archive, err := zip.NewReader(bytes.NewReader(extendedBundle), int64(len(extendedBundle)))
	if err != nil {
		return "", err
	}
	assets := map[string][]byte{}
	for _, entry := range archive.File {
		reader, err := entry.Open()
		if err != nil {
			return "", err
		}
		data, err := io.ReadAll(reader)
		reader.Close()
		if err != nil {
			return "", err
		}
		if strings.HasPrefix(entry.Name, "plugin/") {
			if entry.Name == "plugin/CarPlayMenu-hud.xml" {
				data = carPlayExtendedButton.ReplaceAll(carPlayMenuControls(data), nil)
			} else if entry.Name == "plugin/CarPlayMenu_ALL_Texts.zip" {
				data, err = carPlayMenuTitle(data)
				if err != nil {
					return "", err
				}
			}
			base[entry.Name] = data
		} else {
			assets[strings.TrimPrefix(entry.Name, "extended/")] = data
		}
	}
	script := string(base[carPlayScript])
	line := "[ -f $L ] && export LD_PRELOAD=$L${LD_PRELOAD:+:$LD_PRELOAD}"
	extra := "if [ -f $R/carplaymenu/extended_guidance ] && [ -x " + extendedDir + "/run.sh ]; then exec /bin/ksh " + extendedDir + "/run.sh $B \"$@\"; fi\n"
	if !strings.Contains(script, line) {
		return "", fmt.Errorf("CarPlayDeck route wrapper is missing")
	}
	base[carPlayScript] = []byte(strings.Replace(script, line, extra+line, 1))
	if cluster == "" {
		cluster = "kombi"
	}
	if preview {
		message, err := stageCarPlayAction(r, stage, base, true, false, cluster)
		return message + "\nExtended HUD guidance is compatible with this firmware.", err
	}
	if _, err := r.run("test ! -e "+extendedDir+" || test -f "+extendedDir+"/idrivedeck", nil, 512); err != nil {
		return "", fmt.Errorf("The CarPlayDeck extension folder is already in use.")
	}
	next := stage + "-extended"
	if _, err := r.run("umask 077; mkdir "+next, nil, 512); err != nil {
		return "", err
	}
	defer r.run("rm -rf "+next, nil, 512)
	for name, data := range assets {
		target := next + "/" + name
		if _, err := r.run("umask 077; set -C; cat > "+target, data, 512); err != nil {
			return "", err
		}
		got, err := r.run("cat "+target, nil, len(data)+1)
		if err != nil || !bytes.Equal(got, data) {
			return "", fmt.Errorf("CarPlayDeck extended upload failed: %s", name)
		}
	}
	backup := stage + "-extended-backup"
	cmd := "set -e; chmod 755 " + next + "/*; touch " + next + "/idrivedeck; if test -d " + extendedDir + "; then mv " + extendedDir + " " + backup + "; fi; if ! mv " + next + " " + extendedDir + "; then if test -d " + backup + "; then mv " + backup + " " + extendedDir + "; fi; exit 1; fi"
	if _, err := r.run(cmd, nil, 512); err != nil {
		return "", err
	}
	message, err := stageCarPlayAction(r, stage, base, false, false, cluster)
	if err != nil {
		_, _ = r.run("mv "+extendedDir+" "+next+"; if test -d "+backup+"; then mv "+backup+" "+extendedDir+"; fi", nil, 512)
		return "", err
	}
	if _, err := r.run("touch /var/opt/hmi/data/rw/carplaymenu/extended_guidance", nil, 512); err != nil {
		return "", fmt.Errorf("CarPlayDeck installed but automatic extended guidance could not be enabled: %w", err)
	}
	return message + "\nExtended guidance is enabled automatically on this firmware.", nil
}
