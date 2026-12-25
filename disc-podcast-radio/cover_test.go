package main

import (
	"bytes"
	"image/jpeg"
	"testing"
)

func TestDefaultCoverJPEG(t *testing.T) {
	for _, mediaType := range []string{"podcast", "radio"} {
		data := defaultCoverJPEG(mediaType, "标题", "副标题")
		if len(data) == 0 {
			t.Fatalf("%s: empty cover", mediaType)
		}
		img, err := jpeg.Decode(bytes.NewReader(data))
		if err != nil {
			t.Fatalf("%s: cover is not a valid JPEG: %v", mediaType, err)
		}
		b := img.Bounds()
		if b.Dx() != 320 || b.Dy() != 320 {
			t.Fatalf("%s: size = %dx%d, want 320x320", mediaType, b.Dx(), b.Dy())
		}
	}

	// The two variants only differ in the label colour, so the bytes must not
	// be identical; this also guards the label pass against being skipped.
	if bytes.Equal(defaultCoverJPEG("podcast", "", ""), defaultCoverJPEG("radio", "", "")) {
		t.Fatal("podcast and radio covers are identical")
	}
}

func BenchmarkDefaultCoverJPEG(b *testing.B) {
	for i := 0; i < b.N; i++ {
		if len(defaultCoverJPEG("podcast", "", "")) == 0 {
			b.Fatal("empty cover")
		}
	}
}
