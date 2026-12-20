package main

import (
	"archive/zip"
	"bytes"
	_ "embed"
	"fmt"
	"io"
	"strings"
)

//go:embed carplaydeck/cluster-map.zip
var carPlayMapBundle []byte

const mapDir = "/fs/sda1/mapproject"
const connPath = "/fs/sda0/opt/conn/bin/Connectivity"
const connHash = "6c0b2b369404da1668005a2571258ba6c98b0f18fd238e3773a2bf217e789755"
const mapFirmwarePrefix = "0e12c12ee972cf07"

func mapCompatible(r remoteRunner) bool {
	library, err := r.run("cat /opt/conn/lib/carplay/devctrl/libconn_carplay.so", nil, 32<<20)
	if err != nil || !strings.HasPrefix(digest(library), mapFirmwarePrefix) {
		return false
	}
	conn, err := r.run("cat "+connPath, nil, 32<<20)
	return err == nil && digest(conn) == connHash
}

func mapFiles(base map[string][]byte) (map[string][]byte, error) {
	archive, err := zip.NewReader(bytes.NewReader(carPlayMapBundle), int64(len(carPlayMapBundle)))
	if err != nil {
		return nil, err
	}
	files := make(map[string][]byte)
	for _, entry := range archive.File {
		reader, err := entry.Open()
		if err != nil {
			return nil, err
		}
		data, err := io.ReadAll(reader)
		reader.Close()
		if err != nil {
			return nil, err
		}
		if strings.HasPrefix(entry.Name, "plugin/") {
			if entry.Name == "plugin/CarPlayMenu-hud.xml" {
				data = carPlayMenuControls(data)
			} else if entry.Name == "plugin/CarPlayMenu_ALL_Texts.zip" {
				data, err = carPlayMenuTitle(data)
				if err != nil {
					return nil, err
				}
			}
			base[entry.Name] = data
		} else {
			files[strings.TrimPrefix(entry.Name, "map/")] = data
		}
	}
	// Reuse the existing early boot hook to start the cluster map service.
	boot := string(base["plugin/boot.sh"])
	marker := strings.LastIndex(boot, "exit 0")
	if marker < 0 {
		return nil, fmt.Errorf("CarPlayDeck boot script has no exit")
	}
	base["plugin/boot.sh"] = []byte(boot[:marker] + "if [ -f /fs/sda1/mapproject/idrivedeck ] && [ -z \"$(pidin -p HmiMain3D 2>/dev/null | grep HmiMain3D)\" ]; then /bin/ksh /fs/sda1/mapproject/boot.sh; fi\n" + boot[marker:])
	return files, nil
}

func installCarPlayDeck(r remoteRunner, stage string, base map[string][]byte, preview, removing bool, cluster string) (string, error) {
	if removing {
		message, err := stageCarPlayAction(r, stage, base, preview, true, cluster)
		if err == nil && !preview {
			_, err = r.run("if test -f "+mapDir+"/idrivedeck; then rm -f "+mapDir+"/enable "+mapDir+"/enable.auto-off; fi", nil, 512)
		}
		return message, err
	}
	if cluster != "kombi" && cluster != "both" || !mapCompatible(r) {
		return installStandardOrExtended(r, stage, base, preview, cluster)
	}
	if _, err := r.run("test ! -e "+mapDir+" || test -f "+mapDir+"/idrivedeck", nil, 512); err != nil {
		return installStandardOrExtended(r, stage, base, preview, cluster)
	}
	assets, err := mapFiles(base)
	if err != nil {
		return "", err
	}
	if cluster == "" {
		cluster = "kombi"
	}
	if preview {
		result, err := stageCarPlayAction(r, stage, base, true, false, cluster)
		return result + "\nCompatible cluster-map firmware detected.", err
	}
	next := stage + "-map"
	if _, err := r.run("umask 077; mkdir "+next+"; mkdir "+next+"/bin", nil, 512); err != nil {
		return "", err
	}
	defer func() { _, _ = r.run("rm -rf "+next, nil, 512) }()
	for name, data := range assets {
		target := next + "/" + name
		if _, err := r.run("umask 077; set -C; cat > "+target, data, 512); err != nil {
			return "", err
		}
		got, err := r.run("cat "+target, nil, len(data)+1)
		if err != nil || !bytes.Equal(got, data) {
			return "", fmt.Errorf("CarPlayDeck map upload failed: %s", name)
		}
	}
	command := "set -e; cp " + connPath + " " + next + "/bin/Connectivity; cmp " + connPath + " " + next + "/bin/Connectivity; chmod 755 " + next + "/*.sh " + next + "/bin/Connectivity; echo 1 > " + next + "/idrivedeck; "
	command += "if test -f " + mapDir + "/cpmap.conf; then cp " + mapDir + "/cpmap.conf " + next + "/cpmap.conf; fi; "
	command += "if test -d " + mapDir + "; then mv " + mapDir + " " + stage + "-map-backup; fi; if ! mv " + next + " " + mapDir + "; then if test -d " + stage + "-map-backup; then mv " + stage + "-map-backup " + mapDir + "; fi; exit 1; fi"
	if _, err := r.run(command, nil, 1024); err != nil {
		return "", err
	}
	result, err := stageCarPlayAction(r, stage, base, false, false, cluster)
	if err != nil {
		_, _ = r.run("mv "+mapDir+" "+next+"; if test -d "+stage+"-map-backup; then mv "+stage+"-map-backup "+mapDir+"; fi", nil, 512)
		return "", err
	}
	if _, err := r.run("touch "+mapDir+"/enable", nil, 512); err != nil {
		return result, err
	}
	return result + "\nCluster map available under CarPlayDeck → Cluster map.", nil
}
