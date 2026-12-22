use std::sync::Arc;

use super::support::*;
use crate::appkernel::*;
use crate::error::{CreateDiskErrorKind, SessionError};
use crate::types::*;

#[test]
fn session_config_validation_and_open_failure() {
    let fake = FakeBackend::new();
    let backend: Arc<dyn AppKernelBackend> = fake.clone();
    let invalid = SessionConfig {
        initial_response_queue_capacity: 0,
        initial_session_notice_queue_capacity: 1,
    };
    let error = expect_err(
        crate::session::open_with_backend(invalid, Arc::clone(&backend)),
        "invalid config",
    );
    assert!(matches!(error, SessionError::InvalidConfig));
    assert_eq!(fake.open_calls(), 0);

    let invalid_notice = SessionConfig {
        initial_response_queue_capacity: 1,
        initial_session_notice_queue_capacity: 0,
    };
    let error = expect_err(
        crate::session::open_with_backend(invalid_notice, Arc::clone(&backend)),
        "invalid notice capacity",
    );
    assert!(matches!(error, SessionError::InvalidConfig));
    assert_eq!(fake.open_calls(), 0);

    *fake.open_status.lock().unwrap() = Some(AK_STATUS_DEVICE_BUSY);
    let error = expect_err(
        crate::session::open_with_backend(SessionConfig::default(), backend),
        "open failure",
    );
    assert!(matches!(error, SessionError::AppKernel(status) if status == AK_STATUS_DEVICE_BUSY));
    assert_eq!(fake.open_calls(), 1);

    *fake.open_status.lock().unwrap() = None;
    let backend: Arc<dyn AppKernelBackend> = fake.clone();
    let custom = SessionConfig {
        initial_response_queue_capacity: 7,
        initial_session_notice_queue_capacity: 9,
    };
    let session = crate::session::open_with_backend(custom, backend).expect("open");
    assert_eq!(*fake.open_capacities.lock().unwrap(), (7, 9));
    session.close();
}

#[test]
fn disk_validation_rejects_bad_fields_and_returns_media() {
    let (_fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let base = small_params();

    let cases = vec![
        DiskParams {
            sector_size: 0,
            ..base.clone()
        },
        DiskParams {
            sector_size: 513,
            ..base.clone()
        },
        DiskParams {
            queue_depth: 0,
            ..base.clone()
        },
        DiskParams {
            write_slot_bytes: 0,
            ..base.clone()
        },
        DiskParams {
            read_worker_count: 0,
            ..base.clone()
        },
        DiskParams {
            write_worker_count: 0,
            ..base.clone()
        },
        DiskParams {
            queue_depth: 16385,
            ..base.clone()
        },
        DiskParams {
            read_worker_count: 257,
            ..base.clone()
        },
        DiskParams {
            write_worker_count: 257,
            ..base.clone()
        },
        DiskParams {
            queue_depth: 5000,
            write_worker_count: 4,
            ..base.clone()
        },
        DiskParams {
            write_slot_bytes: 100,
            ..base.clone()
        },
        DiskParams {
            write_slot_bytes: 3000,
            ..base.clone()
        },
        DiskParams {
            sector_size: 1536,
            ..base.clone()
        },
        DiskParams {
            ack_batch_max_ranges: 0,
            ..base.clone()
        },
        DiskParams {
            ack_batch_max_ranges: 129,
            ..base.clone()
        },
        DiskParams {
            friendly_name: "x".repeat(128),
            ..base.clone()
        },
        DiskParams {
            friendly_name: format!("{}😀", "x".repeat(126)),
            ..base.clone()
        },
    ];
    for params in cases {
        let error = session.create_disk(params, media_arc(&media)).unwrap_err();
        assert_eq!(error.kind, CreateDiskErrorKind::InvalidConfig);
        assert!(error.into_media().is_some());
    }

    // 127 code units with a full surrogate pair at the end is accepted.
    let ok_media = FakeMedia::new(MEDIA_SIZE);
    let ok_params = DiskParams {
        friendly_name: format!("{}😀", "x".repeat(125)),
        ..small_params()
    };
    let disk = session
        .create_disk(ok_params, media_arc(&ok_media))
        .expect("127 code units accepted");
    assert_eq!(disk.device_id(), 1);

    // Invalid media sizes map to MediaSizeMismatch.
    let empty_media = FakeMedia::new(0);
    let error = session
        .create_disk(base.clone(), media_arc(&empty_media))
        .unwrap_err();
    assert_eq!(error.kind, CreateDiskErrorKind::MediaSizeMismatch);
    assert!(error.into_media().is_some());

    let unaligned_media = FakeMedia::new(513);
    let error = session
        .create_disk(base, media_arc(&unaligned_media))
        .unwrap_err();
    assert_eq!(error.kind, CreateDiskErrorKind::MediaSizeMismatch);
    assert!(error.into_media().is_some());

    /* 上限之内（单写 worker 64 槽、worker 256、队列 16384）接受。 */
    let boundary_media = FakeMedia::new(MEDIA_SIZE);
    let boundary = DiskParams {
        queue_depth: 16384,
        read_worker_count: 256,
        write_worker_count: 256,
        ..small_params()
    };
    let boundary_disk = session
        .create_disk(boundary, media_arc(&boundary_media))
        .expect("boundary params accepted");
    assert_eq!(boundary_disk.device_id(), 2);
    let _ = disk;
}

#[test]
fn create_disk_failure_returns_media_and_preserves_status() {
    let (fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    fake.set_create_failure(AK_STATUS_REVISION_MISMATCH);
    let error = session
        .create_disk(small_params(), media_arc(&media))
        .unwrap_err();
    assert_eq!(
        error.kind,
        CreateDiskErrorKind::AppKernel(AK_STATUS_REVISION_MISMATCH)
    );
    let returned = error.into_media().expect("media returned");
    assert!(Arc::ptr_eq(
        &returned,
        &(Arc::clone(&media) as Arc<dyn PublicMedia>)
    ));
    assert!(session.disks().is_empty());
    assert!(fake.remove_calls().is_empty());
}

#[test]
fn create_disk_builds_params_and_page_delivery_tables() {
    let (fake, session) = open_default();

    let slot_media = FakeMedia::new(MEDIA_SIZE);
    let slot_disk = session
        .create_disk(small_params(), media_arc(&slot_media))
        .expect("slot disk");
    let slot_shape = slot_disk.snapshot();
    let params = fake.params_for_handle(slot_shape.disk_handle);
    assert_eq!(params.ClientToken, slot_shape.device_id);
    assert_eq!(params.DiskSizeBytes, MEDIA_SIZE as u64);
    assert_eq!(params.SectorSize, 512);
    assert_eq!(params.PageDelivery, 0);
    assert_eq!(params.MediaSection, 0);
    assert_eq!(params.ReadOnly, 0);
    let expected_name: Vec<u16> = DEFAULT_FRIENDLY_NAME.encode_utf16().collect();
    assert_eq!(
        &params.FriendlyName[..expected_name.len()],
        &expected_name[..]
    );
    assert_eq!(params.FriendlyName[expected_name.len()], 0);
    let ops = fake.record_for_handle(slot_shape.disk_handle).ops;
    assert!(ops.read_bytes.is_some());
    assert!(ops.stage_write.is_some());
    assert!(ops.on_event.is_some());
    assert!(ops.read_source.is_some());
    assert!(ops.write_target.is_some());

    let page_media = FakeMedia::with_caps(MEDIA_SIZE, false, false, Some(0x1122));
    let page_disk = session
        .create_disk(
            DiskParams {
                read_only: true,
                ..small_params()
            },
            media_arc(&page_media),
        )
        .expect("page disk");
    let page_shape = page_disk.snapshot();
    let page_params = fake.params_for_handle(page_shape.disk_handle);
    assert_eq!(page_params.PageDelivery, 1);
    assert_eq!(page_params.MediaSection, 0x1122);
    assert_eq!(page_params.ReadOnly, 1);
    let page_ops = fake.record_for_handle(page_shape.disk_handle).ops;
    assert!(page_ops.on_event.is_some());
    assert!(page_ops.read_bytes.is_none());
    assert!(page_ops.stage_write.is_none());
    assert!(page_ops.write_event_finished.is_none());
    assert!(page_ops.read_source.is_none());
    assert!(page_ops.write_target.is_none());

    // A zero section handle keeps slot path.
    let zero_media = FakeMedia::with_caps(MEDIA_SIZE, false, false, Some(0));
    let zero_disk = session
        .create_disk(small_params(), media_arc(&zero_media))
        .expect("slot disk with zero section");
    let zero_params = fake.params_for_handle(zero_disk.snapshot().disk_handle);
    assert_eq!(zero_params.PageDelivery, 0);
    assert_eq!(zero_params.MediaSection, 0);
}

#[test]
fn device_id_auto_allocation_conflict_and_reuse() {
    let (_fake, session) = open_default();
    let media = FakeMedia::new(MEDIA_SIZE);
    let disk1 = session
        .create_disk(small_params(), media_arc(&media))
        .expect("disk 1");
    let disk2 = session
        .create_disk(small_params(), media_arc(&media))
        .expect("disk 2");
    assert_eq!(disk1.device_id(), 1);
    assert_eq!(disk2.device_id(), 2);

    let conflict = session
        .create_disk(
            DiskParams {
                device_id: Some(1),
                ..small_params()
            },
            media_arc(&media),
        )
        .unwrap_err();
    assert_eq!(conflict.kind, CreateDiskErrorKind::DeviceIdInUse);
    assert!(conflict.into_media().is_some());

    let zero = session
        .create_disk(
            DiskParams {
                device_id: Some(0),
                ..small_params()
            },
            media_arc(&media),
        )
        .expect("explicit zero allowed");
    assert_eq!(zero.device_id(), 0);

    assert!(disk1.remove(RemovePolicy::Discard).unwrap().is_some());
    let disk3 = session
        .create_disk(small_params(), media_arc(&media))
        .expect("reuse id 1");
    assert_eq!(disk3.device_id(), 1);
    let ids: Vec<u32> = session.disks().iter().map(Disk::device_id).collect();
    assert_eq!(ids, vec![0, 1, 2]);
}
