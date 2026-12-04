import pytest

import neuron.api as api
from neuron.config import *
from neuron.common import *
from neuron.error import *

class TestNodeTag:


    @description(given="existent driver node", when="add tags to the node", then="add success")
    def test_add_tags_to_node(self):
        response = api.add_node_with_tags(node="modbus-tcp", plugin=PLUGIN_MODBUS_TCP, tags="tag1,tag2")
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']
        response = api.get_nodes(type=1)
        assert 200 == response.status_code
        assert "tag1,tag2" == response.json()['nodes'][0]['tags']
    
    @description(given="existent driver node with tags", when="update tags of the node", then="update success")
    def test_update_tags_of_node(self):
        response = api.update_node_tags(node="modbus-tcp", tags="tag3,tag4,tag5")
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']
        response = api.get_nodes(type=1)
        assert 200 == response.status_code
        assert "tag3,tag4,tag5" == response.json()['nodes'][0]['tags']
    
    @description(given="existent driver node with tags", when="update tags of the node to empty", then="update success")
    def test_update_tags_of_node_to_empty(self):
        response = api.update_node_tags(node="modbus-tcp", tags="")
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']
        response = api.get_nodes(type=1)
        assert 200 == response.status_code
        assert "" == response.json()['nodes'][0]['tags']
    
    @description(given="existent driver node", when="add tags with invalid symbol", then="add failed")
    def test_add_tags_with_invalid_symbol(self):
        response = api.add_node_with_tags(node="modbus-tcp-2", plugin=PLUGIN_MODBUS_TCP, tags="tag1,tag?2")
        assert 400 == response.status_code
        assert NEU_ERR_NODE_TAGS_INVALID == response.json()['error']
    
    @description(given="existent driver node", when="update tags with invalid symbol", then="update failed")
    def test_update_tags_with_invalid_symbol(self):
        response = api.add_node(node="modbus-tcp-2", plugin=PLUGIN_MODBUS_TCP)
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']
        response = api.update_node_tags(node="modbus-tcp-2", tags="tag?3,tag4")
        assert 400 == response.status_code
        assert NEU_ERR_NODE_TAGS_INVALID == response.json()['error']
    
    @description(given="existent driver node", when="add tags exceeding the limit", then="add failed")
    def test_add_tags_exceeding_limit(self):
        response = api.add_node_with_tags(node="modbus-tcp-3", plugin=PLUGIN_MODBUS_TCP, tags="tag1,tag2,tag3,tag4,tag5,tag6")
        assert 400 == response.status_code
        assert NEU_ERR_NODE_TAGS_TOO_MANY == response.json()['error']
    
    @pytest.mark.parametrize("plugin,node_type", [
        pytest.param(PLUGIN_MODBUS_TCP, NEU_NODE_DRIVER, id="driver"),
        pytest.param(PLUGIN_MQTT, NEU_NODE_APP, id="app"),
    ])
    @pytest.mark.parametrize("tags,error", [
        pytest.param("one,two,three,four,five,six", NEU_ERR_NODE_TAGS_TOO_MANY, id="six-tags"),
        pytest.param(",".join(f"tag{i}" for i in range(32)), NEU_ERR_NODE_TAGS_TOO_MANY, id="many-tags"),
        pytest.param("one,two?", NEU_ERR_NODE_TAGS_INVALID, id="invalid-symbol"),
    ])
    @description(given="node with five classification tags", when="update with invalid tags", then="reject without changing tags or stopping Neuron")
    def test_rejected_tag_update_preserves_node(self, plugin, node_type, tags, error, class_setup_and_teardown):
        node = f"tag-validation-{node_type}"
        original_tags = "one,two,three,four,five"
        neuron = class_setup_and_teardown

        response = api.add_node_with_tags(node=node, plugin=plugin, tags="keep")
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']

        response = api.update_node_tags(node=node, tags=original_tags)
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']

        response = api.update_node_tags(node=node, tags=tags)
        assert 400 == response.status_code
        assert error == response.json()['error']

        response = api.get_version()
        assert 200 == response.status_code
        assert neuron.p.poll() is None

        response = api.get_nodes(type=node_type)
        assert 200 == response.status_code
        nodes = [item for item in response.json()['nodes'] if item['name'] == node]
        assert 1 == len(nodes)
        assert original_tags == nodes[0]['tags']

        response = api.update_node_tags(node=node, tags="recovered")
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']
        response = api.get_nodes(type=node_type)
        assert 200 == response.status_code
        nodes = [item for item in response.json()['nodes'] if item['name'] == node]
        assert 1 == len(nodes)
        assert "recovered" == nodes[0]['tags']

        response = api.del_node(node)
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']

    @description(given="node with tags", when="query node by tags", then="query success")
    def test_query_node_by_tags(self):
        response = api.add_node_with_tags(node="modbus-tcp-4", plugin=PLUGIN_MODBUS_TCP, tags="tagA,tagB")
        assert 200 == response.status_code
        assert NEU_ERR_SUCCESS == response.json()['error']

        response = api.get_nodes_by_tags(type=1, tags="tagA")
        assert 200 == response.status_code
        assert 1 == len(response.json()['nodes'])
        assert "modbus-tcp-4" == response.json()['nodes'][0]['name']

        response = api.get_nodes_by_tags(type=1, tags="tagB")
        assert 200 == response.status_code
        assert 1 == len(response.json()['nodes'])
        assert "modbus-tcp-4" == response.json()['nodes'][0]['name']

        response = api.get_nodes_by_tags(type=1, tags="tagC")
        assert 200 == response.status_code
        assert 0 == len(response.json()['nodes'])