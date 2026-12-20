package main

import (
	"errors"
	"fmt"
	"io"
	"net/http"
	"time"
)

func projectionDownload(url, hash string, limit int64) ([]byte, error) {
	client := http.Client{Timeout: 60 * time.Second}
	response, err := client.Get(url)
	if err != nil {
		return nil, err
	}
	defer response.Body.Close()
	if response.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("package download returned %s", response.Status)
	}
	data, err := io.ReadAll(io.LimitReader(response.Body, limit+1))
	if err != nil {
		return nil, err
	}
	if int64(len(data)) > limit || digest(data) != hash {
		return nil, errors.New("downloaded package did not match the release checksum")
	}
	return data, nil
}
