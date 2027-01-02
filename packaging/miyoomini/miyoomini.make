PKG_DIR=$(ROOTDIR)/packaging/miyoomini
APP_DIR=$(BUILDDIR)/mnt/SDCARD/App/Rockbox
ZIP_APP_DIR=mnt/SDCARD/App/Rockbox

define copy-files =
	mkdir -p $(APP_DIR)

	cp $(PKG_DIR)/launch.sh $(APP_DIR)
	cp $(PKG_DIR)/config.json $(APP_DIR)
	cp $(PKG_DIR)/rockbox.png $(APP_DIR)
endef

zip: build
	$(copy-files)

	zip -9 -q $(BUILDDIR)/rockbox*.zip $(ZIP_APP_DIR)/launch.sh
	zip -9 -q $(BUILDDIR)/rockbox*.zip $(ZIP_APP_DIR)/config.json
	zip -9 -q $(BUILDDIR)/rockbox*.zip $(ZIP_APP_DIR)/rockbox.png

	rm -rf $(BUILDDIR)/mnt

tar: build
	$(copy-files)

	tar -rf $(BUILDDIR)/rockbox*.tar $(ZIP_APP_DIR)/launch.sh
	tar -rf $(BUILDDIR)/rockbox*.tar $(ZIP_APP_DIR)/config.json
	tar -rf $(BUILDDIR)/rockbox*.tar $(ZIP_APP_DIR)/rockbox.png

	rm -rf $(BUILDDIR)/mnt

7zip: build
	$(copy-files)

	7z a $(BUILDDIR)/rockbox*.7z $(ZIP_APP_DIR)/launch.sh
	7z a $(BUILDDIR)/rockbox*.7z $(ZIP_APP_DIR)/config.json
	7z a $(BUILDDIR)/rockbox*.7z $(ZIP_APP_DIR)/rockbox.png

	rm -rf $(BUILDDIR)/mnt