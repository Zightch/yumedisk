package report

import (
	"bufio"
	"fmt"
	"hash/fnv"
	"os"
	"strconv"
	"strings"
)

func splitRows(rows []Row, holdout float64) (train, validate []Row) {
	if holdout <= 0 {
		return rows, rows
	}
	if holdout >= 1 {
		return nil, rows
	}
	for _, item := range rows {
		hash := fnv.New32a()
		_, _ = hash.Write([]byte(item.fs + "|" + item.region + "|" + item.id))
		if float64(hash.Sum32()%1000)/1000 < holdout {
			validate = append(validate, item)
		} else {
			train = append(train, item)
		}
	}
	return train, validate
}

func ReadTSV(path string) ([]Row, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()

	var rows []Row
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 0, 64*1024), 1024*1024)
	lineNo := 0
	for scanner.Scan() {
		lineNo++
		line := strings.TrimSpace(scanner.Text())
		if line == "" {
			continue
		}
		fields := strings.Split(line, "\t")
		if len(fields) != 20 {
			return nil, fmt.Errorf("%s:%d has %d columns, want 20", path, lineNo, len(fields))
		}
		if fields[0] == "impl" && fields[1] == "fs" {
			continue
		}
		item, err := parseRow(fields)
		if err != nil {
			return nil, fmt.Errorf("%s:%d: %w", path, lineNo, err)
		}
		rows = append(rows, item)
	}
	if err := scanner.Err(); err != nil {
		return nil, err
	}
	return rows, nil
}

func parseRow(fields []string) (Row, error) {
	size, err := strconv.Atoi(fields[4])
	if err != nil {
		return Row{}, fmt.Errorf("size: %w", err)
	}
	z1, err := strconv.Atoi(fields[11])
	if err != nil {
		return Row{}, fmt.Errorf("zstd1: %w", err)
	}
	z2, err := strconv.Atoi(fields[12])
	if err != nil {
		return Row{}, fmt.Errorf("zstd3: %w", err)
	}
	z3, err := strconv.Atoi(fields[13])
	if err != nil {
		return Row{}, fmt.Errorf("zstd_high: %w", err)
	}
	flate4, err := strconv.Atoi(fields[14])
	if err != nil {
		return Row{}, fmt.Errorf("flate4k: %w", err)
	}
	flate8, err := strconv.Atoi(fields[15])
	if err != nil {
		return Row{}, fmt.Errorf("flate8k: %w", err)
	}
	z1ns, err := strconv.ParseInt(fields[16], 10, 64)
	if err != nil {
		return Row{}, fmt.Errorf("zstd1_ns: %w", err)
	}
	z2ns, err := strconv.ParseInt(fields[17], 10, 64)
	if err != nil {
		return Row{}, fmt.Errorf("zstd3_ns: %w", err)
	}
	z3ns, err := strconv.ParseInt(fields[18], 10, 64)
	if err != nil {
		return Row{}, fmt.Errorf("zstd_high_ns: %w", err)
	}
	return Row{
		side:    fields[0],
		fs:      fields[1],
		region:  fields[2],
		content: fields[3],
		payload: fields[6],
		feature: fields[19],
		id:      fields[5],
		size:    size,
		z1:      z1,
		z2:      z2,
		z3:      z3,
		flate4:  flate4,
		flate8:  flate8,
		z1ns:    z1ns,
		z2ns:    z2ns,
		z3ns:    z3ns,
	}, nil
}
