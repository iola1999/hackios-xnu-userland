static void check_output_planes(CMBaseObjectRef front, size_t width, size_t height, uint32_t format)
{
    CVPixelBufferPoolRef pool = NULL;
    CFMutableDictionaryRef attributes = (CFMutableDictionaryRef)new_dict();
    put(attributes, "Width", number_i(width));
    put(attributes, "Height", number_i(height));
    put(attributes, "PixelFormatType", number_i(format));
    put(attributes, "IOSurfaceProperties", new_dict());
    assert(CVPixelBufferPoolCreate(NULL, NULL, attributes, &pool) == kCVReturnSuccess);
    CFRelease(attributes);
    CFMutableDictionaryRef configs = (CFMutableDictionaryRef)new_dict();
    CFMutableDictionaryRef primary = (CFMutableDictionaryRef)new_dict();
    put(primary, "BufferPool", pool);
    put(configs, "PrimaryScaler", primary);
    assert(stream_set_property(front, CFSTR("VideoOutputConfigurations"), configs) == 0);
    CFRelease(configs);
    __block unsigned plane_callbacks = 0;
    pixel_buffer_handler plane_handler = Block_copy(^(CVPixelBufferRef image, CMTime pts) {
        (void)pts;
        assert(CVPixelBufferGetPixelFormatType(image) == format);
        size_t chroma_width = CVPixelBufferGetWidthOfPlane(image, 1);
        size_t chroma_height = CVPixelBufferGetHeightOfPlane(image, 1);
        assert(chroma_width == (width + 1) / 2);
        assert(chroma_height == (format == PF_X422 ? height : (height + 1) / 2));
        assert(CVPixelBufferLockBaseAddress(image, 0) == kCVReturnSuccess);
        const uint16_t *y16 = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        const uint16_t *uv16 = CVPixelBufferGetBaseAddressOfPlane(image, 1);
        size_t stride16 = CVPixelBufferGetBytesPerRowOfPlane(image, 1) / sizeof(uint16_t);
        assert((y16[0] & 0xff) == 0 && y16[0] > 0);
        if (format == PF_X422)
            assert(uv16[0] == uv16[stride16]);
        for (size_t y = 0; y < chroma_height; y++) {
            for (size_t x = 0; x < chroma_width * 2; x++) {
                uint16_t sample = uv16[y * stride16 + x];
                assert((sample & 0xff) == 0 && sample > 0);
            }
        }
        CVPixelBufferUnlockBaseAddress(image, 0);
        plane_callbacks++;
    });
    CFMutableDictionaryRef handlers = (CFMutableDictionaryRef)new_dict();
    CFMutableDictionaryRef entry = (CFMutableDictionaryRef)new_dict();
    put(entry, "PixelBufferHandler", plane_handler);
    put(handlers, "PrimaryScaler", entry);
    assert(stream_set_property(front, CFSTR("VideoOutputHandlers"), handlers) == 0);
    CFRelease(handlers);
    complete_capture();
    hold_after_capture = 1;
    stream_of(front)->state = CAM_STREAM_ACTIVE;
    assert(worker(front) == NULL);
    assert(plane_callbacks == 1);
    hold_after_capture = 0;
    assert(stream_stop(front) == 0);
}
