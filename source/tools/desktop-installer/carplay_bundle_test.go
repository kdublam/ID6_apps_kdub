package main

import (
	"archive/zip"
	"bytes"
	"encoding/xml"
	"io"
	"strings"
	"testing"
)

func TestCarPlayDeckBundleMenus(t *testing.T) {
	base, err := readCarPlayPayload(carPlayBase)
	if err != nil {
		t.Fatal(err)
	}
	original := base["plugin/CarPlayMenu-hud.xml"]
	types := []struct {
		name    string
		archive []byte
		wanted  string
	}{
		{"standard", nil, "HUD effects"},
		{"map", carPlayMapBundle, "Cluster map"},
		{"extended", extendedBundle, "action=\"200\""},
		{"entrynav", carPlayEntryBundle, "Display layout"},
	}
	for _, tc := range types {
		t.Run(tc.name, func(t *testing.T) {
			menu := original
			texts := base["plugin/CarPlayMenu_ALL_Texts.zip"]
			if tc.archive != nil {
				z, err := zip.NewReader(bytes.NewReader(tc.archive), int64(len(tc.archive)))
				if err != nil {
					t.Fatal(err)
				}
				for _, f := range z.File {
					if strings.HasSuffix(f.Name, ".xml") || strings.HasSuffix(f.Name, "_Texts.zip") {
						r, err := f.Open()
						if err != nil {
							t.Fatal(err)
						}
						data, err := io.ReadAll(r)
						r.Close()
						if err != nil {
							t.Fatal(err)
						}
						if strings.HasSuffix(f.Name, ".xml") {
							menu = data
						} else {
							texts = data
						}
					}
				}
			}
			if tc.name != "entrynav" {
				menu = carPlayMenuControls(menu)
				texts, err = carPlayMenuTitle(texts)
				if err != nil {
					t.Fatal(err)
				}
				if carPlayRemovedButtons.Match(menu) || !bytes.Contains(menu, []byte(`<button action="9"`)) {
					t.Fatal("unexpected restart or car selection control")
				}
			}
			var doc any
			if err := xml.Unmarshal(menu, &doc); err != nil {
				t.Fatal(err)
			}
			if !bytes.Contains(menu, []byte(tc.wanted)) || !bytes.Contains(menu, []byte("CarPlayDeck")) || bytes.Contains(menu, []byte("text=\"About\"")) {
				t.Fatal("unexpected menu")
			}
			z, err := zip.NewReader(bytes.NewReader(texts), int64(len(texts)))
			if err != nil {
				t.Fatal(err)
			}
			for _, f := range z.File {
				r, err := f.Open()
				if err != nil {
					t.Fatal(err)
				}
				data, err := io.ReadAll(r)
				r.Close()
				if err != nil {
					t.Fatal(err)
				}
				if strings.HasSuffix(f.Name, ".txt") && string(carPlayTitle.Find(data)) != "1=CarPlayDeck" {
					t.Fatal(f.Name)
				}
				if tc.name != "entrynav" && strings.HasSuffix(f.Name, ".txt") &&
					string(carPlayRestartTitle.Find(data)) != "6=Restart iDrive" {
					t.Fatal("unexpected restart label", f.Name)
				}

			}
		})
	}
}

func TestCarPlayDeckOnOffRestart(t *testing.T) {
	files, err := readCarPlayPayload(carPlayBase)
	if err != nil {
		t.Fatal(err)
	}
	menu := string(files["plugin/restart.sh"])
	if !strings.Contains(menu, "OnOffDSICommander") || !strings.Contains(menu, "appreset") ||
		strings.Contains(menu, "libcpreboot.so") || strings.Contains(menu, "slay") {
		t.Fatal("CarPlayDeck menu restart does not use OnOff appreset exclusively")
	}
	installer := string(files[carPlayScript])
	_, reset, found := strings.Cut(installer, "restart_unit() {")
	reset, _, ended := strings.Cut(reset, "\n}\n")
	if !found || !ended || !strings.Contains(reset, "restart_idrive") || strings.Contains(reset, "libcpreboot.so") {
		t.Fatal("CarPlayDeck installer restart does not use OnOff appreset exclusively")
	}
}
