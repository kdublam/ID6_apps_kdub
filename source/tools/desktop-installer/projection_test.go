package main

import (
	"archive/zip"
	"bytes"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestProjectionModelSelection(t *testing.T) {
	for _, in := range []request{
		{Platform: "unlisted", Apps: []string{"BoostDeck"}}, {Platform: "unlisted", Projection: "carplay-hud"},
		{Platform: "entry", EntryNav: true, Projection: "android-usb"}, {Platform: "nbt", Projection: "unlisted"},
		{Platform: "nbt", Projection: "android-usb", Apps: []string{"HudTest"}}, {Platform: "nbt", Projection: "other-projection"}, {Platform: "nbt", Projection: "wired-carplay"}, {Platform: "nbt", Projection: "android-usb"},
	} {
		result := perform(in)
		if result.State != "" || result.Message == "" {
			t.Fatalf("accepted incompatible selection: %+v", in)
		}
	}
}

func TestLocalizedCarPlayTitle(t *testing.T) {
	var data bytes.Buffer
	w := zip.NewWriter(&data)
	f, _ := w.Create("en-US.txt")
	io.WriteString(f, "100000=English\r\n1=Settings\r\n11=Turn\r\n")
	w.Close()
	b, err := carPlayMenuTitle(data.Bytes())
	if err != nil {
		t.Fatal(err)
	}
	z, err := zip.NewReader(bytes.NewReader(b), int64(len(b)))
	if err != nil {
		t.Fatal(err)
	}
	fin, err := z.Open("en-US.txt")
	if err != nil {
		t.Fatal(err)
	}
	defer fin.Close()
	content, err := io.ReadAll(fin)
	if err != nil || string(content) != "100000=English\r\n1=CarPlayDeck\r\n11=Turn\r\n" {
		t.Fatal(string(content), err)
	}
}

func TestProjectionReleaseFixtures(t *testing.T) {
	dir := os.Getenv("ID6_PROJECTION_FIXTURES")
	if dir == "" {
		t.Skip("set ID6_PROJECTION_FIXTURES to run with downloaded releases")
	}
	data, err := os.ReadFile(filepath.Join(dir, "nbtevo-carplay-advanced.zip"))
	if err != nil {
		t.Fatal(err)
	}
	files, err := readCarPlayPayload(data)
	if err != nil {
		t.Fatal(err)
	}
	if len(files) != len(carPlayHUDFiles)+1 {
		t.Fatal("incomplete HUD release")
	}
	xml := string(files["plugin/CarPlayMenu-hud.xml"])
	for _, s := range []string{`insertStateID="20"`, `insertAfterFocusID="8195"`, `text="CarPlayDeck"`} {
		if !strings.Contains(xml, s) {
			t.Fatal(s)
		}
	}
	trans := files["plugin/CarPlayMenu_ALL_Texts.zip"]
	langs, err := zip.NewReader(bytes.NewReader(trans), int64(len(trans)))
	if err != nil {
		t.Fatal(err)
	}
	for _, f := range langs.File {
		r, err := f.Open()
		if err != nil {
			t.Fatal(err)
		}
		content, err := io.ReadAll(r)
		r.Close()
		if err != nil || string(carPlayTitle.Find(content)) != "1=CarPlayDeck" {
			t.Fatal(f.Name, err)
		}
	}
}
