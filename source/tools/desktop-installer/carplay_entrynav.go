package main

import (
	"archive/zip"
	"bytes"
	"crypto/rand"
	_ "embed"
	"encoding/hex"
	"fmt"
	"io"
	"strings"
)

//go:embed carplaydeck/entrynav.zip
var carPlayEntryBundle []byte

//go:embed carplaydeck/entrynav-install.sh
var carPlayEntryScript []byte

func entryCarPlay(r remoteRunner, preview, removing bool) (string, error) {
	var nonce [8]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return "", err
	}
	stage := "/tmp/carplaydeck-" + hex.EncodeToString(nonce[:])
	if _, err := r.run("umask 077; mkdir "+stage, nil, 512); err != nil {
		return "", err
	}
	defer r.run("rm -rf "+stage, nil, 512)
	upload := func(name string, content []byte) error {
		target := stage + "/" + name
		if _, err := r.run("umask 077; set -C; cat > "+target, content, 512); err != nil {
			return err
		}
		got, err := r.run("cat "+target, nil, len(content)+1)
		if err != nil || !bytes.Equal(got, content) {
			return fmt.Errorf("CarPlayDeck upload failed: %s", name)
		}
		return nil
	}
	if err := upload("setup.sh", carPlayEntryScript); err != nil {
		return "", err
	}
	action := "check"
	if removing {
		action = "uninstall"
	} else {
		archive, err := zip.NewReader(bytes.NewReader(carPlayEntryBundle), int64(len(carPlayEntryBundle)))
		if err != nil {
			return "", err
		}
		if _, err := r.run("mkdir -p "+stage+"/app "+stage+"/systemd/CARPLAY.service.d "+stage+"/systemd/apnl6.service.d", nil, 512); err != nil {
			return "", err
		}
		for _, file := range archive.File {
			reader, err := file.Open()
			if err != nil {
				return "", err
			}
			content, err := io.ReadAll(reader)
			reader.Close()
			if err != nil {
				return "", err
			}
			if err := upload(file.Name, content); err != nil {
				return "", err
			}
		}
		if !preview {
			action = "install"
		}
	}
	output, err := r.run("cd "+stage+" && sh setup.sh "+action, nil, 8192)
	if err != nil {
		return "", fmt.Errorf("CarPlayDeck: %w\n%s", err, strings.TrimSpace(string(output)))
	}
	return strings.TrimSpace(string(output)), nil
}
